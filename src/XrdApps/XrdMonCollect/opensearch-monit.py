#!/usr/bin/env python3
"""Make the CERN MONIT variant of an OpenSearch Dashboards saved-objects file.

Usage: opensearch-monit.py [--tenant <t>] [--type <monit_type>] <in> [<out>]

MONIT keeps the OTLP log records of a tenant in the data stream
monit-logs-ss4o_<tenant>-<monit_type> of monit-timberprivate.cern.ch. The
records have the field paths of the _bulk documents of xrdmoncollect
(attributes.*, resource.*, @timestamp), thus the visualizations need no
change. The variant has:

  - the index pattern monit-logs-ss4o_<tenant>-<monit_type>*;
  - the suffix "-monit" on the id of each object and of each reference, so
    that the two sets can be in the same OpenSearch Dashboards;
  - the suffix " (CERN MONIT)" on the title of each dashboard.

The defaults are the tenant "xrootd" and the type "xrootd". Without <out>,
the variant goes to standard output. dashboards-check.py checks that the
shipped variants are the output of this program for their base files.
"""

import json
import sys

SUFFIX = "-monit"


def convert(text, tenant="xrootd", monit_type="xrootd"):
    """The MONIT variant of the saved objects in text (NDJSON)."""
    pattern = f"monit-logs-ss4o_{tenant}-{monit_type}*"
    out = []
    for line in text.splitlines():
        if not line.strip():
            continue
        obj = json.loads(line)
        obj["id"] += SUFFIX
        for ref in obj.get("references", []):
            ref["id"] += SUFFIX
        attrs = obj.setdefault("attributes", {})
        if obj["type"] == "index-pattern":
            attrs["title"] = pattern
        elif obj["type"] == "dashboard":
            attrs["title"] += " (CERN MONIT)"
        out.append(json.dumps(obj))
    return "\n".join(out) + "\n"


def main(argv):
    opts = {"--tenant": "xrootd", "--type": "xrootd"}
    args = []
    i = 0
    while i < len(argv):
        if argv[i] in opts and i + 1 < len(argv):
            opts[argv[i]] = argv[i + 1]
            i += 2
        else:
            args.append(argv[i])
            i += 1
    if len(args) not in (1, 2):
        sys.exit(__doc__.split("\n\n")[1])
    with open(args[0], encoding="utf-8") as f:
        text = convert(f.read(), opts["--tenant"], opts["--type"])
    if len(args) == 2:
        with open(args[1], "w", encoding="utf-8") as f:
            f.write(text)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main(sys.argv[1:])
