#!/usr/bin/env python3
"""The control commands' settings (runtime/control_settings.c): each list of names has one for every value its range
allows. One was missing for XeSS, and `get` and `report` read past the list and closed the game (#1763).
The compiler does the counting's other half (the ranges are settings.h's enums), without building anything."""
import os
import re
import subprocess
import sys

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
src = open(os.path.join(root, "runtime", "control_settings.c"), encoding="utf-8").read()
table = src[src.index("static const Setting settings[] = {"):]
table = table[: table.index("\n};")]
rows = re.findall(r'\bI\((\w+),\s*([^,]+),\s*([^,]+),\s*"([^"]*)"\)', table)
rows += re.findall(r'\{"([^"]+)",[^,]+,\s*INT,\s*([^,]+),\s*([^,]+),\s*"([^"]*)"\}', table)
if len(rows) != len(re.findall(r'"[^"|]*\|[^"]*"', table)):
    sys.exit("setting names: a list of names this check doesn't understand (tools/test_setting_names.py)")
c = '#include "settings.h"\n'
for key, _, top, names in rows:
    c += '_Static_assert((%s) + 1 == %d, "%s: %d names");\n' % (top, names.count("|") + 1, key, names.count("|") + 1)
r = subprocess.run((sys.argv[1:] or ["cc"]) + ["-fsyntax-only", "-I" + os.path.join(root, "runtime"), "-x", "c", "-"],
                   input=c, text=True)
print("setting names: %s" % ("%d lists ok" % len(rows) if not r.returncode else "FAILED"))
sys.exit(r.returncode)
