#!/bin/bash
# Test the Batocera installer, boot service and uninstaller against a fake
# Batocera 44 root (SATURN_HW_ROOT), on any Linux x86_64 with python3 and cc.
#
#   sh tools/batocera/install_test.sh [CORE_SO]
#
# With CORE_SO (the real core), the load test loads it; without, a stub .so
# that only has retro_api_version() stands in.
set -u
here=$(cd "$(dirname "$0")" && pwd)
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
fails=0
ok()   { echo "ok: $*"; }
bad()  { echo "FAIL: $*"; fails=$((fails + 1)); return 1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

# --- the core and the payload ---------------------------------------------------
if [ $# -ge 1 ]; then
   so=$1
else
   printf 'unsigned retro_api_version(void) { return 1; }\n' > "$W/stub.c"
   cc -shared -fPIC -o "$W/stub.so" "$W/stub.c" || { echo "FAIL: cannot build the stub core"; exit 1; }
   so=$W/stub.so
fi
sh "$here/make_payload.sh" "$so" "$W/out" > /dev/null || { echo "FAIL: make_payload.sh"; exit 1; }
P=$W/out/saturn-hw
check "payload has SHA256SUMS for 7 files" '[ "$(wc -l < "$P/SHA256SUMS")" = 7 ]'
check "payload archive" '[ -s "$W/out/saturn-hw.tar.gz" ]'

# .gitattributes keeps tools/batocera LF, but the .info at the top of a Windows
# checkout (core.autocrlf) is CRLF; and a script edited on Windows may be too.
# The payload must have no CR.
mkdir -p "$W/crlf/tools/batocera"
for f in "$here"/*; do sed 's/$/\r/' "$f" > "$W/crlf/tools/batocera/$(basename "$f")"; done
cp "$here/make_payload.sh" "$W/crlf/tools/batocera/make_payload.sh"
sed 's/$/\r/' "$here/../../mednafen_saturn_hw_libretro.info" > "$W/crlf/mednafen_saturn_hw_libretro.info"
sh "$W/crlf/tools/batocera/make_payload.sh" "$so" "$W/crlf-out" > /dev/null 2>&1
check "payload from CRLF sources has no CR" \
   '[ -f "$W/crlf-out/saturn-hw/install.sh" ] && ! grep -q "$(printf "\r")" "$W/crlf-out/saturn-hw"/*.sh "$W/crlf-out/saturn-hw"/*.info "$W/crlf-out/saturn-hw"/*.py "$W/crlf-out/saturn-hw"/saturn-hw-ctl "$W/crlf-out/saturn-hw"/*.service'

# --- a fake Batocera 44 ---------------------------------------------------------
R=$W/root
B=$W/bin
STOCK_CFG='<?xml version="1.0"?>
<systemList>
    <system>
        <fullname>Mega Drive</fullname>
        <name>megadrive</name>
        <emulators>
            <emulator name="libretro">
                <cores>
                    <core default="true">genesisplusgx</core>
                </cores>
            </emulator>
        </emulators>
    </system>
    <system>
        <fullname>Saturn</fullname>
        <name>saturn</name>
        <path>/userdata/roms/saturn</path>
        <extension>.chd .cue</extension>
        <emulators>
            <emulator name="libretro">
                <cores>
                    <core default="true">beetle-saturn</core>
                    <core incompatible_extensions=".ccd">yabasanshiro</core>
                </cores>
            </emulator>
            <emulator name="yabause">
                <cores>
                    <core default="true">yabause</core>
                </cores>
            </emulator>
        </emulators>
    </system>
</systemList>'
CONF_TEXT='saturn.emulator=libretro
saturn.core=mednafen_saturn_hw
saturn["Sonic R (Europe).cue"].core=mednafen_saturn_hw
saturn["Other.cue"].core=beetle-saturn
saturn.retroarchcore.beetle_saturn_vdp1_renderer=opengl
global.retroarch.menu_driver=ozone'
make_root() {
   rm -rf "$R" "$B"
   mkdir -p "$R/usr/lib/libretro" "$R/usr/share/libretro/info" "$R/usr/share/emulationstation" \
            "$R/usr/share/batocera" "$R/userdata/system/configs/emulationstation" \
            "$R/userdata/system/services" "$B"
   printf '%s\n' "$STOCK_CFG" > "$R/usr/share/emulationstation/es_systems.cfg"
   echo stock > "$R/usr/lib/libretro/beetle-saturn_libretro.so"
   printf '%s\n' "$CONF_TEXT" > "$R/userdata/system/batocera.conf"
   echo "44 2026/11/17 12:00" > "$R/usr/share/batocera/batocera.version"
   cat > "$B/batocera-es-swissknife" <<'EOF'
#!/bin/sh
[ "$1" = --version ] && [ -n "${FAKE_VERSION:-}" ] && echo "$FAKE_VERSION 2026/11/17 12:00"
EOF
   cat > "$B/batocera-services" <<EOF
#!/bin/sh
echo "\$*" >> "$W/services.log"
EOF
   cat > "$B/curl" <<EOF
#!/bin/sh
echo "\$*" >> "$W/curl.log"
EOF
   chmod 755 "$B"/*
   rm -f "$W/services.log" "$W/curl.log"
}
run() { env SATURN_HW_ROOT="$R" PATH="$B:$PATH" "$@" > "$W/run.log" 2>&1; }
D=$R/userdata/system/mednafen-saturn-hw
L_SO=$R/usr/lib/libretro/mednafen_saturn_hw_libretro.so
L_INFO=$R/usr/share/libretro/info/mednafen_saturn_hw_libretro.info
OV=$R/userdata/system/configs/emulationstation/es_systems_saturn_hw.cfg
SVC=$R/userdata/system/services/mednafen_saturn_hw
cores_of() { # system emulator -> core names in the overlay, space separated
   python3 - "$OV" "$1" "$2" <<'EOF'
import sys, xml.etree.ElementTree as ET
r = ET.parse(sys.argv[1]).getroot()
for s in r.findall("system"):
    if s.findtext("name") == sys.argv[2]:
        for e in s.find("emulators").findall("emulator"):
            if e.get("name") == sys.argv[3]:
                print(" ".join(c.text for c in e.find("cores").findall("core")))
EOF
}
nothing_installed() {
   [ ! -e "$D" ] && [ ! -L "$L_SO" ] && [ ! -L "$L_INFO" ] && [ ! -e "$OV" ] && [ ! -e "$SVC" ]
}

# --- 1. install -------------------------------------------------------------------
make_root
stock_md5=$(md5sum < "$R/usr/share/emulationstation/es_systems.cfg")
run env FAKE_VERSION=44 bash "$P/install.sh"; rc=$?
check "install exits 0" '[ $rc = 0 ]' || cat "$W/run.log"
check "install says INSTALLED" 'grep -q "^INSTALLED" "$W/run.log"'
check "core link points into userdata" '[ "$(readlink "$L_SO")" = "$D/mednafen_saturn_hw_libretro.so" ]'
check "info link points into userdata" '[ "$(readlink "$L_INFO")" = "$D/mednafen_saturn_hw_libretro.info" ]'
check "load test ran" 'grep -q "core loads (libretro API 1)" "$W/run.log"'
check "overlay: saturn libretro cores = stock + ours" '[ "$(cores_of saturn libretro)" = "beetle-saturn yabasanshiro mednafen_saturn_hw" ]'
check "overlay: other saturn emulators kept" '[ "$(cores_of saturn yabause)" = "yabause" ]'
check "overlay: default and attributes kept" 'grep -q "<core default=\"true\">beetle-saturn</core>" "$OV" && grep -q "incompatible_extensions=\".ccd\"" "$OV"'
check "overlay: only saturn, only name + emulators" '[ "$(grep -c "<system>" "$OV")" = 1 ] && ! grep -q -e "<path>" -e "<extension>" -e "<fullname>" "$OV"'
check "stock es_systems.cfg unchanged" '[ "$(md5sum < "$R/usr/share/emulationstation/es_systems.cfg")" = "$stock_md5" ]'
check "service installed, executable" '[ -x "$SVC" ]'
check "service enabled" 'grep -qx "enable mednafen_saturn_hw" "$W/services.log"'
check "EmulationStation asked to reload" 'grep -q "127.0.0.1:1234/reloadgames" "$W/curl.log"'
check "stock core untouched" '[ "$(cat "$R/usr/lib/libretro/beetle-saturn_libretro.so")" = stock ]'

# --- 2. install again: same result ------------------------------------------------
run env FAKE_VERSION=44 bash "$P/install.sh"; rc=$?
check "second install exits 0" '[ $rc = 0 ]'
check "second install: core listed once" '[ "$(cores_of saturn libretro)" = "beetle-saturn yabasanshiro mednafen_saturn_hw" ]'
run env FAKE_VERSION=44 bash "$D/install.sh"; rc=$?
check "install from the installed copy exits 0" '[ $rc = 0 ]' || cat "$W/run.log"

# --- 3. boot service: links gone after "reboot", stock list changed ------------
rm -f "$L_SO" "$L_INFO"
sed -i 's|<core default="true">yabause</core>|<core default="true">yabause</core><core>kronos</core>|' \
   "$R/usr/share/emulationstation/es_systems.cfg"
run bash "$SVC" start; rc=$?
check "service start exits 0" '[ $rc = 0 ]' || cat "$W/run.log"
check "service start restores the links" '[ -L "$L_SO" ] && [ -L "$L_INFO" ]'
check "service start follows the new stock list" '[ "$(cores_of saturn yabause)" = "yabause kronos" ]'
run bash "$SVC" start; check "service start again: overlay unchanged" 'grep -q "overlay unchanged" "$W/run.log"'
run bash "$SVC" status; check "service status reports ok" '[ "$(grep -c "^ok" "$W/run.log")" = 3 ]'

# --- 4. uninstall ------------------------------------------------------------------
run bash "$D/uninstall.sh"; rc=$?
check "uninstall exits 0" '[ $rc = 0 ]' || cat "$W/run.log"
check "uninstall removes everything" 'nothing_installed'
check "service disabled" 'grep -qx "disable mednafen_saturn_hw" "$W/services.log"'
check "batocera.conf: this core's lines gone, others kept" \
   '[ "$(cat "$R/userdata/system/batocera.conf")" = "$(printf "saturn.emulator=libretro\nsaturn[\"Other.cue\"].core=beetle-saturn\nglobal.retroarch.menu_driver=ozone")" ]'
check "stock core untouched after uninstall" '[ "$(cat "$R/usr/lib/libretro/beetle-saturn_libretro.so")" = stock ]'

# --- 5. refusals: nothing changed -------------------------------------------------
make_root
run env FAKE_VERSION=43 bash "$P/install.sh"; rc=$?
check "refuses Batocera 43" '[ $rc = 1 ] && grep -q "this is Batocera 43" "$W/run.log" && nothing_installed'
run env FAKE_VERSION=43 SATURN_HW_ANY_VERSION=1 bash "$P/install.sh"; rc=$?
check "SATURN_HW_ANY_VERSION=1 skips the version check" '[ $rc = 0 ]'
run bash "$D/uninstall.sh"

make_root
run bash "$P/install.sh"; rc=$?
check "version from batocera.version when swissknife says nothing" '[ $rc = 0 ] && grep -q "^Batocera 44" "$W/run.log"'
run bash "$D/uninstall.sh"

make_root
echo foreign > "$L_SO"
run env FAKE_VERSION=44 bash "$P/install.sh"; rc=$?
check "refuses a foreign file at the core path" '[ $rc = 1 ] && [ "$(cat "$L_SO")" = foreign ] && [ ! -e "$D" ] && [ ! -e "$OV" ]'
run bash "$R/../out/saturn-hw/uninstall.sh"
check "uninstall leaves a foreign file alone" '[ "$(cat "$L_SO")" = foreign ]'

make_root
cp -r "$P" "$W/damaged"; echo x >> "$W/damaged/mednafen_saturn_hw_libretro.info"
run env FAKE_VERSION=44 bash "$W/damaged/install.sh"; rc=$?
check "refuses files that do not match SHA256SUMS" '[ $rc = 1 ] && grep -q "do not match SHA256SUMS" "$W/run.log" && nothing_installed'

make_root
sed -i 's|<emulator name="libretro">\(.*\)|<emulator name="other">\1|' "$R/usr/share/emulationstation/es_systems.cfg"
run env FAKE_VERSION=44 bash "$P/install.sh"; rc=$?
check "refuses a Saturn entry without a libretro emulator" '[ $rc = 1 ] && grep -q "not what this installer expects" "$W/run.log" && nothing_installed'

make_root
cp -r "$P" "$W/notelf"; echo "not a library" > "$W/notelf/mednafen_saturn_hw_libretro.so"
(cd "$W/notelf" && sha256sum mednafen_saturn_hw_libretro.so mednafen_saturn_hw_libretro.info install.sh \
   uninstall.sh saturn-hw-ctl es_overlay.py mednafen_saturn_hw.service > SHA256SUMS)
run env FAKE_VERSION=44 bash "$W/notelf/install.sh"; rc=$?
check "a core that does not load is rolled back" '[ $rc = 1 ] && grep -q "does not load" "$W/run.log" && nothing_installed'

make_root
printf '<systemList><system><name>saturn</name><path>/x</path></system></systemList>\n' \
   > "$R/userdata/system/configs/emulationstation/es_systems_mine.cfg"
run env FAKE_VERSION=44 bash "$P/install.sh"; rc=$?
check "warns about another Saturn overlay" '[ $rc = 0 ] && grep -q "es_systems_mine.cfg also changes the Saturn system" "$W/run.log"'

echo
if [ $fails = 0 ]; then echo "all passed"; else echo "$fails failed"; exit 1; fi
