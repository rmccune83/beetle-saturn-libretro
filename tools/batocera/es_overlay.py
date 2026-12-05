#!/usr/bin/env python3
"""Write the EmulationStation overlay that adds mednafen_saturn_hw to Saturn.

Usage: es_overlay.py STOCK_ES_SYSTEMS_CFG OUTPUT_CFG

Batocera 44's EmulationStation applies /userdata/system/configs/emulationstation/
es_systems_*.cfg on top of the stock es_systems.cfg, matching systems by <name>
and replacing each child element it finds as a whole. <emulators> is replaced,
not merged, so the overlay carries the stock Saturn <emulators> block with one
<core> added to the libretro emulator. Nothing else is overridden; defaults
(default="true") stay as they are.

The output is rewritten only when its content changes. Exit status 0 on
success, 1 when the stock file does not have the expected shape (nothing is
written then).
"""
import os
import sys
import xml.etree.ElementTree as ET

CORE = "mednafen_saturn_hw"


def fail(msg):
    sys.stderr.write("es_overlay: %s\n" % msg)
    sys.exit(1)


def main():
    if len(sys.argv) != 3:
        fail("usage: es_overlay.py STOCK_CFG OUTPUT_CFG")
    stock, out = sys.argv[1], sys.argv[2]
    try:
        root = ET.parse(stock).getroot()
    except (OSError, ET.ParseError) as e:
        fail("cannot read %s: %s" % (stock, e))
    if root.tag != "systemList":
        fail("%s: root element is <%s>, expected <systemList>" % (stock, root.tag))
    saturn = [s for s in root.findall("system")
              if (s.findtext("name") or "").strip() == "saturn"]
    if len(saturn) != 1:
        fail("%s: %d <system> entries named saturn, expected 1" % (stock, len(saturn)))
    emulators = saturn[0].find("emulators")
    if emulators is None:
        fail("%s: the saturn system has no <emulators>" % stock)
    libretro = [e for e in emulators.findall("emulator") if e.get("name") == "libretro"]
    if len(libretro) != 1:
        fail("%s: the saturn system has %d libretro emulators, expected 1"
             % (stock, len(libretro)))
    cores = libretro[0].find("cores")
    if cores is None:
        fail("%s: the saturn libretro emulator has no <cores>" % stock)
    names = [(c.text or "").strip() for c in cores.findall("core")]
    if CORE not in names:
        ET.SubElement(cores, "core").text = CORE
        names.append(CORE)

    overlay = ET.Element("systemList")
    system = ET.SubElement(overlay, "system")
    ET.SubElement(system, "name").text = "saturn"
    system.append(emulators)
    for e in overlay.iter():
        if len(e):
            e.text = None
        e.tail = None
    if hasattr(ET, "indent"):
        ET.indent(overlay, space="    ")
    text = ('<?xml version="1.0" encoding="UTF-8"?>\n'
            "<!-- Written by the Beetle Saturn HW installer (es_overlay.py) from\n"
            "     %s; rewritten at every boot. Remove with uninstall.sh. -->\n"
            "%s\n" % (stock, ET.tostring(overlay, encoding="unicode")))

    try:
        with open(out, encoding="utf-8") as f:
            if f.read() == text:
                print("overlay unchanged; saturn libretro cores: %s" % " ".join(names))
                return
    except OSError:
        pass
    d = os.path.dirname(out)
    if d:
        os.makedirs(d, exist_ok=True)
    tmp = "%s.tmp.%d" % (out, os.getpid())
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(text)
    os.replace(tmp, out)
    print("overlay written; saturn libretro cores: %s" % " ".join(names))


if __name__ == "__main__":
    main()
