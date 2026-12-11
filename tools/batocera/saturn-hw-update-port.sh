#!/bin/bash
# Batocera Ports entry "Beetle Saturn HW Update", installed as
# /userdata/roms/ports/saturn-hw-update.sh. Runs saturn-hw-update in a full
# screen xterm, so it can be started with a controller from EmulationStation;
# the window closes by itself afterwards. Output also goes to
# /userdata/system/logs/saturn-hw-update.log.
R="${SATURN_HW_ROOT:-}"  # tests only
U="$R/userdata/system/mednafen-saturn-hw/saturn-hw-update"
LOG="$R/userdata/system/logs/saturn-hw-update.log"
mkdir -p "$(dirname "$LOG")"
if [ ! -f "$U" ]; then
   echo "$U is missing; reinstall Beetle Saturn HW." > "$LOG"
   exit 1
fi

export DISPLAY="${DISPLAY:-:0.0}"
inner="bash '$U' 2>&1 | tee '$LOG'; echo; echo 'Closing in 20 seconds (Enter closes now).'; read -t 20 _ || true"
if command -v xterm >/dev/null 2>&1 \
   && xterm -fs 18 -maximized -fg white -bg black -fa DejaVuSansMono -en UTF-8 \
            -title "Beetle Saturn HW Update" -e bash -c "$inner"; then
   exit 0
fi
# No display or no xterm: update without a window.
bash "$U" > "$LOG" 2>&1
