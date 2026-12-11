#!/bin/bash
# Remove the Beetle Saturn HW core (mednafen_saturn_hw) from Batocera:
#     bash /userdata/system/mednafen-saturn-hw/uninstall.sh
# Removes the /usr links (only if they are this installer's), the boot service,
# the EmulationStation overlay, the Ports entry, the lines in batocera.conf that select this core
# or set its GPU renderer options, and /userdata/system/mednafen-saturn-hw.
# Saves, states and BIOS files are not touched.
#
# SATURN_HW_ROOT prefixes every absolute path (tests only).
set -u
R="${SATURN_HW_ROOT:-}"
CORE=mednafen_saturn_hw
DEST="$R/userdata/system/mednafen-saturn-hw"
SVC_NAME=mednafen_saturn_hw
SVC="$R/userdata/system/services/$SVC_NAME"
OVERLAY="$R/userdata/system/configs/emulationstation/es_systems_saturn_hw.cfg"
CONF="$R/userdata/system/batocera.conf"
LINK_SO="$R/usr/lib/libretro/${CORE}_libretro.so"
LINK_INFO="$R/usr/share/libretro/info/${CORE}_libretro.info"

say() { [ "${SATURN_HW_QUIET:-0}" = 1 ] || printf '%s\n' "$*"; }

say "Removing Beetle Saturn HW"

for p in "$LINK_SO:$DEST/${CORE}_libretro.so" "$LINK_INFO:$DEST/${CORE}_libretro.info"; do
   l="${p%%:*}"; t="${p#*:}"
   if [ -L "$l" ] && [ "$(readlink "$l")" = "$t" ]; then
      rm -f "$l" && say "removed $l"
   elif [ -e "$l" ]; then
      say "left $l alone (not this installer's link)"
   fi
done

if command -v batocera-services >/dev/null 2>&1; then
   batocera-services disable "$SVC_NAME" >/dev/null 2>&1
fi
[ -e "$SVC" ] && rm -f "$SVC" && say "removed the boot service $SVC_NAME"
[ -e "$OVERLAY" ] && rm -f "$OVERLAY" && say "removed $OVERLAY"

# Lines like saturn.core=mednafen_saturn_hw, saturn["Game.cue"].core=...,
# saturn.folder["/x"].core=...; and this core's own options
# (beetle_saturn_vdp1_*, which the stock core does not have).
if [ -f "$CONF" ] && grep -q -E "\.core=$CORE[[:space:]]*\$|\.retroarchcore\.beetle_saturn_vdp1_" "$CONF"; then
   sed -i -E "/^saturn[^=]*\.core=$CORE[[:space:]]*\$/d; /^[^=]*\.retroarchcore\.beetle_saturn_vdp1_/d" "$CONF" \
      && say "removed this core's lines from $CONF"
fi

PORTS="$R/userdata/roms/ports"
if [ -e "$PORTS/saturn-hw-update.sh" ] || [ -e "$PORTS/images/saturn-hw-update.png" ]; then
   rm -f "$PORTS/saturn-hw-update.sh" "$PORTS/images/saturn-hw-update.png"
   say "removed the Ports entry"
fi
if [ -f "$PORTS/gamelist.xml" ] && [ -f "$DEST/ports_entry.py" ]; then
   python3 "$DEST/ports_entry.py" remove "$PORTS/gamelist.xml" \
      || say "warning: could not take the entry out of $PORTS/gamelist.xml"
fi

[ -d "$DEST" ] && rm -rf "$DEST" && say "removed $DEST"

curl -s -m 10 -o /dev/null "http://127.0.0.1:1234/reloadgames" \
   && say "EmulationStation is reloading its systems"
say "Done. The stock Saturn core is unchanged."
