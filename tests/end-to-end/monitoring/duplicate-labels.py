#!/usr/bin/env python3
"""Print each series of a Prometheus text exposition, read from the standard
input, which has a label name more than one time. Prometheus refuses a scrape
with such a series."""
import re
import sys

for line in sys.stdin:
    if line.startswith("#") or "{" not in line:
        continue
    labels = line[line.index("{") + 1:line.rindex("}")]
    names = re.findall(r'([A-Za-z_][A-Za-z0-9_]*)="(?:[^"\\]|\\.)*"', labels)
    if len(names) != len(set(names)):
        sys.stdout.write(line)
