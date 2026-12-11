#!/usr/bin/env python3
"""Add or remove the "Beetle Saturn HW Update" game in the Ports gamelist.

Usage: ports_entry.py add|remove GAMELIST_XML

The entry is matched by its <path> (./saturn-hw-update.sh). Other games are
left as they are. "add" creates the gamelist if there is none; the file is
rewritten only when its content changes. Exit status 0 on success, 1 when the
gamelist cannot be read (nothing is written then).
"""
import os
import sys
import xml.etree.ElementTree as ET

PATH = "./saturn-hw-update.sh"
FIELDS = [
    ("path", PATH),
    ("name", "Beetle Saturn HW Update"),
    ("desc", "Checks GitHub for a new release of the Beetle Saturn HW core "
             "(mednafen_saturn_hw) and installs it when there is one."),
    ("image", "./images/saturn-hw-update.png"),
    ("developer", "Beetle Saturn HW"),
    ("genre", "Tools"),
]


def fail(msg):
    sys.stderr.write("ports_entry: %s\n" % msg)
    sys.exit(1)


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("add", "remove"):
        fail("usage: ports_entry.py add|remove GAMELIST_XML")
    action, gl = sys.argv[1], sys.argv[2]
    old = None
    if os.path.exists(gl):
        try:
            with open(gl, encoding="utf-8") as f:
                old = f.read()
            root = ET.fromstring(old)
        except (OSError, ET.ParseError) as e:
            fail("cannot read %s: %s" % (gl, e))
        if root.tag != "gameList":
            fail("%s: root element is <%s>, expected <gameList>" % (gl, root.tag))
    elif action == "remove":
        return
    else:
        root = ET.Element("gameList")

    for g in root.findall("game"):
        if (g.findtext("path") or "").strip() == PATH:
            root.remove(g)
    if action == "add":
        g = ET.SubElement(root, "game")
        for tag, text in FIELDS:
            ET.SubElement(g, tag).text = text

    for e in root.iter():
        if len(e):
            e.text = None
        e.tail = None
    if hasattr(ET, "indent"):
        ET.indent(root, space="\t")
    text = '<?xml version="1.0"?>\n%s\n' % ET.tostring(root, encoding="unicode")
    if text == old:
        return
    d = os.path.dirname(gl)
    if d:
        os.makedirs(d, exist_ok=True)
    tmp = "%s.tmp.%d" % (gl, os.getpid())
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(text)
    os.replace(tmp, gl)


if __name__ == "__main__":
    main()
