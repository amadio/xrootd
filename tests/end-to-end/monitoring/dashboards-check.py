#!/usr/bin/env python3
"""Validate the dashboards and index template shipped with xrdmoncollect.

Nothing else checks these files: they are data, not code, so a typo in a
metric name or a duplicated panel id survives every build and only shows up
as an empty panel in somebody's Grafana. The checks here are cheap and catch
the two ways these files actually rot.

The interesting one is coverage. Metrics are added to the decoder far more
often than dashboards are revisited, so this asserts in *both* directions:
every metric a panel queries has to exist in the sources, and every metric the
sources register has to appear on some dashboard.

Usage: dashboards-check.py <source-root>
"""

import importlib.util
import json
import pathlib
import re
import sys

# Grafana's own variables, which are never declared in templating.list.
BUILTIN_VARS = {
    "__rate_interval", "__interval", "__interval_ms", "__range", "__range_s",
    "__range_ms", "__auto_interval", "__from", "__to", "__all", "__name",
    "__field", "__series", "__value", "__dashboard", "__user", "__org",
    "__timeFilter", "timeFilter", "__auto",
}

# A query that groups, in either PromQL or LogQL: the aggregation modifiers
# in both spellings (`sum by (x)` and `sum(...) by (x)`) plus the top-k
# functions, which group implicitly.
GROUPED = re.compile(r'\b(?:by|without)\s*\(|\b(?:topk|bottomk)\s*\(')

# Metrics that deliberately appear on no dashboard. Keep this empty if you
# can: an entry here is a metric nobody can see.
UNCHARTED = set()

errors = []
notes = []


def fail(msg):
    errors.append(msg)


# Files that register metrics. Every registration -- whether it goes straight
# to counterSeries() or through one of the local helpers (OBS, perOp, delta)
# -- passes the short name first and the help text second, so that pair is
# what we match on rather than the name of the call, which varies.
REGISTRARS = ("XrdMonCollect.cc", "XrdMonDecode.cc")
REGISTER_CALL = re.compile(
    r'\(\s*"([a-z][a-z0-9_]{2,})"\s*,\s*(?:k[A-Z]\w*Help|"[^"]*\s[^"]*")',
    re.S)
# Functions which register metrics in a subsystem which their caller gives:
# the STOMP destinations exist in the collector and in the shoveler.
SHARED_REGISTRAR = re.compile(r'^void (stompMetrics)\(', re.M)
SHARED_SUBSYSTEMS = {"collector", "shoveler"}
PROCESS_CALL = re.compile(
    r'\bobserve(?:Counter|Gauge)<[\w:]+>\(\s*"([a-z][a-z0-9_]+)"')
REGISTRY_API = re.compile(r'\b(?:counterSeries|gaugeSeries|histogramSeries|'
                          r'observeCounter|observeGauge)\b')
# Labels Prometheus attaches at scrape time, plus the global site label and
# the histogram bucket bound. None of them appear in a registration.
IMPLICIT_LABELS = {"instance", "job", "site", "le"}


def label_set(text, pos):
    """The label names of the registration whose arguments start at `pos`.

    Deliberately narrow: the label vector has to follow the help text
    immediately as a brace literal. A registration that passes its labels as a
    variable, or builds them with a helper that prepends a common prefix,
    returns None and goes unchecked -- reading those would need to understand
    the helper, and guessing would report labels that are really there as
    missing.
    """
    tail = text[pos:pos + 600]
    opening = re.match(r'\s*,\s*(?=\{\{)', tail)
    if not opening:
        return None
    depth, end = 0, opening.end()
    start = end
    while end < len(tail):
        if tail[end] == "{":
            depth += 1
        elif tail[end] == "}":
            depth -= 1
            if depth == 0:
                break
        end += 1
    else:
        return None
    return set(re.findall(r'\{\s*"([a-z_]+)"', tail[start:end + 1]))


def load_sources(root):
    """Map every registered metric to the file that registers it.

    The exposed name is <prefix>_<subsystem>_<name>: the prefix is fixed as
    "xrootd", and the subsystem is whichever subsystem() call most recently
    preceded the registration, so the shoveler's families are not confused
    with the collector's. The decoder reaches its subsystem through a pointer
    and never names it, so everything there is the collector's.
    """
    metrics, labels = {}, {}
    share = root / "src/XrdApps/XrdMonCollect"
    for path in sorted(share.glob("*.cc")):
        text = path.read_text(encoding="utf-8", errors="replace")
        if path.name not in REGISTRARS:
            if REGISTRY_API.search(text):
                fail(f"{path.name} registers metrics but is not scanned -- "
                     f"add it to REGISTRARS in this test")
            continue
        subsystems = [(m.start(), m.group(1))
                      for m in re.finditer(r'subsystem\("(\w+)"\)', text)]
        # A function which registers in the subsystem of its caller: its
        # metrics are in each subsystem whose code calls it.
        shared_spans = []
        for fm in SHARED_REGISTRAR.finditer(text):
            end = text.find("\n}\n", fm.end())
            callers = {name for pos, name in subsystems
                       if any(c.start() > pos for c in
                              re.finditer(re.escape(fm.group(1)) + r'\(\s*\*?\w',
                                          text))}
            shared_spans.append((fm.start(), end, sorted(callers & SHARED_SUBSYSTEMS)))
        for m in REGISTER_CALL.finditer(text):
            span = next((sp for sp in shared_spans if sp[0] < m.start() < sp[1]), None)
            if span:
                for sub in span[2]:
                    metrics[f"xrootd_{sub}_{m.group(1)}"] = path.name
                continue
            sub = "collector"
            for pos, name in subsystems:
                if pos < m.start():
                    sub = name
            full = f"xrootd_{sub}_{m.group(1)}"
            metrics[full] = path.name
            found = label_set(text, m.end())
            if found is not None:
                labels[full] = found | IMPLICIT_LABELS
        # The metrics of the process are registered by XrdMetrics, for the
        # collector and for the server, in the subsystem "process" of the
        # collector without prefix, so they have their standard names.
        if "RegisterProcessMetrics(" in text:
            shared = root / "src/XrdMetrics/XrdMetricsProcess.cc"
            for m in PROCESS_CALL.finditer(shared.read_text(encoding="utf-8")):
                metrics[f"process_{m.group(1)}"] = shared.name
    return metrics, labels


def metric_names(expr):
    """Metric names in a PromQL expression, minus histogram suffixes."""
    out = set()
    for name in re.findall(r'\b(?:xrootd|process)_[a-z0-9_]+', expr):
        out.add(re.sub(r'_(bucket|sum|count)$', '', name))
    return out


def walk(node, key, out):
    if isinstance(node, dict):
        for k, v in node.items():
            if k == key and isinstance(v, str):
                out.append(v)
            else:
                walk(v, key, out)
    elif isinstance(node, list):
        for v in node:
            walk(v, key, out)


def check_dashboard(path, seen_uids, registered, labels, charted):
    try:
        dash = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as e:
        fail(f"{path.name}: not valid JSON: {e}")
        return

    for field in ("uid", "title", "panels", "templating", "tags"):
        if field not in dash:
            fail(f"{path.name}: missing top-level '{field}'")
    if "uid" not in dash:
        return

    uid = dash["uid"]
    if uid in seen_uids:
        fail(f"{path.name}: uid '{uid}' already used by {seen_uids[uid]}")
    seen_uids[uid] = path.name

    if "xrootd" not in dash.get("tags", []):
        fail(f"{path.name}: tags must include 'xrootd' -- the cross-dashboard "
             f"link dropdown finds siblings by that tag")

    # Panel ids must be unique, including the row panels.
    ids = [p["id"] for p in dash.get("panels", []) if "id" in p]
    for pid in {i for i in ids if ids.count(i) > 1}:
        fail(f"{path.name}: panel id {pid} used {ids.count(pid)} times")

    # Every panel type has to be declared, or import warns.
    declared = {r["id"] for r in dash.get("__requires", [])}
    used = {p["type"] for p in dash.get("panels", [])} - {"row"}
    for kind in sorted(used - declared):
        fail(f"{path.name}: panel type '{kind}' is used but not in __requires")
    for kind in sorted(declared - used - {"grafana", "prometheus", "loki"}):
        fail(f"{path.name}: __requires declares unused panel type '{kind}'")

    # A grouped query hands the panel a table-shaped frame -- one row per
    # label value -- rather than one frame per series. Reducing that
    # (values: false) collapses it to a single item named after the value
    # column, which is what the panel then draws instead of the categories.
    for panel in dash.get("panels", []):
        if panel.get("type") not in ("piechart", "bargauge"):
            continue
        exprs = [t.get("expr", "") for t in panel.get("targets", [])]
        if not any(GROUPED.search(e) for e in exprs):
            continue
        if not panel.get("options", {}).get("reduceOptions", {}).get("values"):
            fail(f"{path.name}: panel {panel['id']} {panel.get('title')!r} "
                 f"groups by a label but has reduceOptions.values=false -- it "
                 f"will draw one item named after the value column")

    # Every $variable has to be declared.
    declared_vars = {v["name"] for v in dash["templating"]["list"]}
    body = json.dumps(dash)
    for var in set(re.findall(r'\$\{?(\w+)', body)):
        if var not in declared_vars and var not in BUILTIN_VARS:
            fail(f"{path.name}: '${var}' is used but not declared in "
                 f"templating.list")

    # Metric names, for Prometheus dashboards only; the Loki ones use LogQL
    # over document attributes, which have no registry to check against.
    inputs = dash.get("__inputs", [])
    if not any(i.get("pluginId") == "prometheus" for i in inputs):
        return
    exprs = []
    walk(dash.get("panels", []), "expr", exprs)
    walk(dash["templating"]["list"], "query", exprs)
    walk(dash["templating"]["list"], "definition", exprs)
    for expr in exprs:
        for name in metric_names(expr):
            if name not in registered:
                fail(f"{path.name}: '{name}' is not a metric xrdmoncollect "
                     f"emits")
            charted.add(name)
        check_labels(path.name, expr, labels)


def all_panels(panels):
    """The panels, with the ones inside collapsed rows."""
    for panel in panels:
        yield panel
        yield from all_panels(panel.get("panels", []))


def check_server_dashboard(path, seen_uids):
    """A dashboard for the metrics of the server (src/XrdMetrics).

    The names of the server metrics are not checked here: the server makes
    them in many components, and some only with a plugin. The check is on the
    structure, and on one rule: the main dashboard must work with the metrics
    of xrootd alone, so only a dashboard with the tag 'node_exporter' may use
    the metrics of the node_exporter (node_*).
    """
    try:
        dash = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as e:
        fail(f"{path.name}: not valid JSON: {e}")
        return

    uid = dash.get("uid")
    if not uid:
        fail(f"{path.name}: missing top-level 'uid'")
    elif uid in seen_uids:
        fail(f"{path.name}: uid '{uid}' already used by {seen_uids[uid]}")
    seen_uids[uid] = path.name

    tags = dash.get("tags", [])
    if "xrootd" not in tags:
        fail(f"{path.name}: tags must include 'xrootd'")

    panels = list(all_panels(dash.get("panels", [])))
    ids = [p["id"] for p in panels if "id" in p]
    for pid in sorted({i for i in ids if ids.count(i) > 1}):
        fail(f"{path.name}: panel id {pid} used {ids.count(pid)} times")

    declared = {r["id"] for r in dash.get("__requires", [])}
    for kind in sorted({p["type"] for p in panels} - {"row"} - declared):
        fail(f"{path.name}: panel type '{kind}' is used but not in __requires")

    # "$1" is a capture group of label_replace(), not a variable
    declared_vars = {v["name"] for v in dash["templating"]["list"]}
    for var in set(re.findall(r'\$\{?(\w+)', json.dumps(dash))):
        if (var not in declared_vars and var not in BUILTIN_VARS
                and not var.isdigit()):
            fail(f"{path.name}: '${var}' is used but not declared in "
                 f"templating.list")

    exprs = []
    walk(dash.get("panels", []), "expr", exprs)
    walk(dash["templating"]["list"], "query", exprs)
    uses_node = any(re.search(r'\bnode_[a-z0-9_]+', e) for e in exprs)
    if uses_node and "node_exporter" not in tags:
        fail(f"{path.name}: uses node_* metrics without the tag "
             f"'node_exporter' -- the dashboard of the server must work with "
             f"the metrics of xrootd alone")
    if "node_exporter" in tags and not uses_node:
        fail(f"{path.name}: has the tag 'node_exporter' but uses no node_* "
             f"metric")


def check_labels(fname, expr, labels):
    """Selectors and by() clauses must name labels the metric really has.

    Getting this wrong costs nothing at query time -- Prometheus matches
    nothing and the panel is simply empty -- so it is the mistake most likely
    to ship unnoticed.
    """
    def known(name):
        return labels.get(re.sub(r'_(bucket|sum|count)$', '', name))

    for name, selector in re.findall(r'(xrootd_[a-z0-9_]+)\{([^}]*)\}', expr):
        have = known(name)
        if have is None:
            continue
        for extra in sorted(set(re.findall(r'(\w+)\s*=~?"', selector)) - have):
            fail(f"{fname}: {name} has no '{extra}' label "
                 f"(it has {', '.join(sorted(have))})")

    for m in re.finditer(r'\bby\s*\(([^)]*)\)\s*\(', expr):
        group, body = m.group(1), aggregated(expr, m.end())
        wanted = {g.strip() for g in group.split(",") if g.strip()}
        for name in set(re.findall(r'xrootd_[a-z0-9_]+', body)):
            have = known(name)
            if have is None:
                continue
            for extra in sorted(wanted - have):
                fail(f"{fname}: cannot group {name} by '{extra}' "
                     f"(it has {', '.join(sorted(have))})")


def aggregated(expr, start):
    """The operand of an aggregation: the text from `start`, which is after
    its opening parenthesis, to the parenthesis that closes it. What follows,
    for example `and on (server) (...)`, is not grouped by its labels."""
    depth = 1
    for pos in range(start, len(expr)):
        if expr[pos] == "(":
            depth += 1
        elif expr[pos] == ")":
            depth -= 1
            if depth == 0:
                return expr[start:pos]
    return expr[start:]


def mapped_fields(mapping, prefix=""):
    """The field paths of an index mapping, as "a.b.c"."""
    out = set()
    for name, field in mapping.get("properties", {}).items():
        path = prefix + name
        if "properties" in field:
            out |= mapped_fields(field, path + ".")
        else:
            out.add(path)
    return out


def check_opensearch_fields(share, template):
    """Each document field which an OpenSearch saved object uses must be in
    the template. The template has the fields of the decoder, thus a field of
    a dashboard which is not in it has another name now, and its panel is
    empty."""
    fields = mapped_fields(template.get("template", {}).get("mappings", {}))
    used = re.compile(r'\b(?:attributes|resource)\.[A-Za-z0-9_.]+[A-Za-z0-9_]')
    count = 0
    for path in sorted(share.glob("opensearch-*.ndjson")):
        for line in path.read_text(encoding="utf-8").splitlines():
            for name in sorted(set(used.findall(line))):
                count += 1
                if name not in fields:
                    fail(f"{path.name}: the field {name} is not in "
                         f"opensearch-template.json")
    notes.append(f"{count} fields of the OpenSearch objects are in the template")


def check_monit_variants(share):
    """Each OpenSearch saved-objects file has a variant for CERN MONIT,
    opensearch-<name>-monit.ndjson, which opensearch-monit.py makes from it.
    A change of the base file without the variant leaves the dashboards in
    MONIT behind."""
    script = share / "opensearch-monit.py"
    if not script.is_file():
        fail("opensearch-monit.py not found")
        return
    spec = importlib.util.spec_from_file_location("opensearch_monit", script)
    monit = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(monit)
    count = 0
    for base in sorted(share.glob("opensearch-*.ndjson")):
        if base.stem.endswith("-monit"):
            continue
        variant = base.with_name(base.stem + "-monit.ndjson")
        if not variant.is_file():
            fail(f"{base.name} has no variant {variant.name}")
            continue
        want = monit.convert(base.read_text(encoding="utf-8"))
        if variant.read_text(encoding="utf-8") != want:
            fail(f"{variant.name} is not the output of opensearch-monit.py "
                 f"for {base.name}: run it again")
        count += 1
    notes.append(f"{count} MONIT variants of the OpenSearch objects agree")


def main():
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    share = root / "src/XrdApps/XrdMonCollect"
    if not share.is_dir():
        print(f"not a source tree: {root}", file=sys.stderr)
        return 2

    registered, labels = load_sources(root)
    if len(registered) < 40:
        fail(f"only {len(registered)} metrics found in the sources -- the "
             f"scan is broken, not the dashboards")
    notes.append(f"{len(registered)} metrics registered in the sources, "
                 f"{len(labels)} with a checkable label set")

    seen_uids, charted = {}, set()
    dashboards = sorted(share.glob("grafana-*.json"))
    if not dashboards:
        fail("no grafana-*.json found")
    for path in dashboards:
        check_dashboard(path, seen_uids, registered, labels, charted)
    notes.append(f"{len(dashboards)} dashboards, {len(charted)} metrics charted")

    for name in sorted(set(registered) - charted - UNCHARTED):
        fail(f"{name} ({registered[name]}) appears on no dashboard")

    server = sorted((root / "src/XrdMetrics").glob("grafana-*.json"))
    if not server:
        fail("no grafana-*.json found in src/XrdMetrics")
    for path in server:
        check_server_dashboard(path, seen_uids)
    notes.append(f"{len(server)} server dashboards")

    # The OpenSearch saved objects and index template are plain JSON/NDJSON.
    for path in sorted(share.glob("opensearch-*.ndjson")):
        for lineno, line in enumerate(path.read_text(encoding="utf-8")
                                      .splitlines(), 1):
            if not line.strip():
                continue
            try:
                json.loads(line)
            except json.JSONDecodeError as e:
                fail(f"{path.name}:{lineno}: not valid JSON: {e}")
    try:
        template = json.loads((share / "opensearch-template.json")
                              .read_text(encoding="utf-8"))
    except (json.JSONDecodeError, OSError) as e:
        fail(f"opensearch-template.json: {e}")
        template = None
    if template is not None:
        check_opensearch_fields(share, template)
    check_monit_variants(share)

    for note in notes:
        print(f"ok: {note}")
    for err in errors:
        print(f"FAIL: {err}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
