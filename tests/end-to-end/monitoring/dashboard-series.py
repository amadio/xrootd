#!/usr/bin/env python3
"""Check that a server has a series for each metric of a dashboard.

A dashboard for one role of the server must not have a panel without data.
This reads the metrics of a server in the Prometheus text format from the
standard input, and prints each metric of the dashboards which has no series
there: the file, the panel and the metric. Metrics of other exporters
(node_*) are not checked.

Usage: dashboard-series.py [--allow name[,name...]] <dashboard.json>... < metrics
"""

import json
import re
import sys

OURS = re.compile(r'\b(?:xrootd|process|http_server)_[a-z0-9_]+')


def panels_of(panels):
    for panel in panels:
        yield panel
        yield from panels_of(panel.get("panels", []))


def main():
    args = sys.argv[1:]
    allow = set()
    if args and args[0] == "--allow":
        allow = set(args[1].split(","))
        args = args[2:]
    if not args:
        print(__doc__, file=sys.stderr)
        return 2

    have = set()
    for line in sys.stdin:
        if line and line[0] not in "#\n":
            have.add(re.match(r'[A-Za-z_:][A-Za-z0-9_:]*', line).group(0))

    missing = 0
    for path in args:
        with open(path, encoding="utf-8") as f:
            dash = json.load(f)
        for panel in panels_of(dash.get("panels", [])):
            for target in panel.get("targets", []):
                for name in sorted(set(OURS.findall(target.get("expr", "")))):
                    if name in have or name in allow:
                        continue
                    print(f"{path.rsplit('/', 1)[-1]}: panel {panel.get('id')} "
                          f"'{panel.get('title')}': no series of {name}")
                    missing += 1
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
