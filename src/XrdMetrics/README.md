# XrdMetrics

`XrdMetrics` is a new XRootD component that adds native instrumentation support.
It's a small, lock-free, Prometheus- and OpenTelemetry-aware metrics system
built into the common `XrdUtils` library. Therefore, it may be linked by any
component and/or plugin. This means that it makes it possible to add monitoring
features both to the server and the client sides using the same library, as well
as into external applications linking against XRootD (e.g. EOS, and ROOT).

The library exposes an `XrdMetrics::Collector` instance by default, and allows
additional instances to be registered and scraped. From a collector instance,
developers can declare subsystems, which are collections of related metrics,
and within a subsystem metric families can be defined such as counters, gauges,
histograms, and summaries. The process-wide registry keeps track of the whole
hierarchy of objects, starting at the collector instances.

Metrics are exposed on the server-side by a new `XrdHttpMetricsExporter` plugin
that serves them via HTTP under a configurable endpoint, or pushes them
periodically to a configurable endpoint in Prometheus text exposition format, or
OTLP/JSON.

## Object model

The object structure is as shown below, with a unique, process-wide
`CollectorRegistry` owning all top-level `Collector` instances. When scraping,
the `CollectorRegistry` iterates through each `Collector`, its `Subsystems`,
and metric families and serializes everything into a buffer that can be served
or written out to a file (for example, at the end of a batch job in the case of
the client).

```
CollectorRegistry          # process-wide directory of Collectors (one scrape/push)
  └─ Collector             # a named prefix + frozen global labels + subsystems
       └─ Subsystem        # a group of metric families ("sched", "cms", "http", ...)
            └─ Family      # a metric name, family formed by the sets of labels
                 └─ Series/Instrument   Counter / Gauge / Histogram / Summary
```

Lifetime is **strictly nested**: a `Collector` outlives its `Subsystem`s, which
outlive their families, which outlive their series. Back-pointers rely on this, so
you should never heap-allocate a `Collector` that may outlive the code using it.
The process has one collector for each prefix, which the `CollectorRegistry`
makes at the first use and never destroys:

```cpp
XrdMetrics::Collector& c = XrdMetrics::GetCollector("xrootd");
```

`GetCollector(prefix)` is the short form of
`CollectorRegistry::instance().collector(prefix)`. All the components of the
process which use the same prefix share the collector, and all that they
register on it is scraped. The server and its plugins use the prefix `xrootd`.
The empty prefix is for metrics which have a standard name. A component can
call `GetCollector()` before `main()`. A collector which you make yourself must
exist before a metric family is registered on it.

All examples below use `namespace XrdMetrics`.

## Quick start

A subsystem author grabs a `Subsystem`, then creates instruments once.
Instruments are returned by reference, and can be cached. One should hold on to
the reference to avoid having to perform lookups on the hot path. After metrics
are all registered, which should happen during the initialization phase,
updating is usually a simple increment or assignment, as the instruments are all
handled internally with relaxed atomics, and the operator expose only the
operations necessary for each of them to function. For example, a simple metric
to count file open events can be declared as shown below:

```cpp
#include "XrdMetrics/XrdMetricsInstrument.hh"   // Counter, Gauge, Histogram, Summary
#include "XrdMetrics/XrdMetricsRegistry.hh"     // Collector, Subsystem, CollectorRegistry

XrdMetrics::Subsystem& ofs = XrdMetrics::GetCollector("xrootd").subsystem("ofs");

auto m_Opens = ofs.counter<std::uint64_t>("opens_total", "file opens");

// ... later, on the hot path (lock-free):
++m_Opens;
```

The full metric names are then of the form `<prefix>_<subsystem>_<name>`, e.g.
`xrootd_ofs_file_ops_total`. Metric and label names are validated at creation
(`[a-zA-Z_:][a-zA-Z0-9_:]*` / `[a-zA-Z_][a-zA-Z0-9_]*`); an invalid name throws
`std::invalid_argument`.

When the metric to be exposed is the value of an existing variable that is used
in delicate control logic, `XrdMetrics` can use an *observed* counter or gauge,
which captures a reference to a variable to read its value only at scrape time,
without having to change pre-existing code. For example, the number of threads
in `XrdScheduler` is exposed as a metric by an observed gauge.

All instruments update through relaxed atomics, without locks on the update
path, so they are safe to increment concurrently from many threads.

## Metric types (instruments)

### Counter — monotonic (`uint64_t` or `double`)

Counters are templated on their underlying type. The examples below show two
examples for an integer and a floating point counter.

```cpp
Counter<std::uint64_t>& c = collector.subsystem("ops").counter<std::uint64_t>("requests_total");
++c;         // pre-increment
c++;         // post-increment
c += 5;      // add
c.value();   // read  -> 7

Counter<double>& cpu = collector.subsystem("proc").counter<double>("cpu_seconds_total", "cpu time");
cpu += 1.5;  // accumulates fractional amounts
```

A `Counter` as shown above only exposes a `operator()++` to increment its value,
resetting and setting to a specific value are not allowed operations on it.
Monotonicity is enforced by the type itself. This ensure that mistakes in usage
can become compile-time errors rather than silent bugs.

### Gauge — up/down (`int64_t` or `double`)

`Gauges`, on the other hand, support more operators, so their value can be set
at will. This type of metric is what you'd use to keep track of memory usage,
for example, by setting it to the current number of bytes in use.

```cpp
Gauge<std::int64_t>& g = collector.subsystem("sched").gauge<std::int64_t>("threads");
g = 8;  g += 2;  g -= 3;  ++g;  --g;   // -> 7
```

### Histogram — bucketed observations

Buckets are given as upper bounds; a `+Inf` bucket is added implicitly and the
serializer emits cumulative `_bucket`, plus `_sum` and `_count`:

```cpp
auto& h = collector.subsystem("io").histogram("size_bytes", {1, 2, 5}, "io sizes");
h.observe(0.5);  h.observe(1.5);  h.observe(3);  h.observe(10);
// xrootd_io_size_bytes_bucket{le="1"} 1 ... {le="+Inf"} 4 ; _sum 15 ; _count 4
```

### Summary — sum + count, no quantiles

Client-side quantiles are intentionally omitted so series stay aggregatable across
instances; a summary emits only `_sum` and `_count`:

```cpp
auto& s = collector.subsystem("xrootd").summary("request_bytes", "request sizes");
s.observe(100);  s.observe(250);  s.observe(50);
// xrootd_xrootd_request_bytes_sum 400 ; _count 3
```

## Labels and families

To attach variable labels, create a *family* and pick a series with `.labels({...})`
(positional, in declared order). The same values return the same cached handle:

```cpp
auto& fam = collector.subsystem("ops")
    .counterFamily<std::uint64_t>("requests_total", "requests", {"verb"} /*var labels*/);

fam.labels({"open"}) += 3;
fam.labels({"read"}) += 5;
fam.labels({"open"});   // same handle as before
```

`histogramFamily`, `summaryFamily` and `gaugeFamily` work the same way.

Labels come from three sources and are always emitted in this order — **global**
(registry-wide), then **family const**, then **variable**:

```cpp
Collector collector("xrootd", {{"instance", "h1"}});          // global label
auto& fam = collector.subsystem("ops")
    .counterFamily<std::uint64_t>("requests_total", "", {"verb"}, {{"proto", "xroot"}});
fam.labels({"open"});
// xrootd_ops_requests_total{instance="h1",proto="xroot",verb="open"}
```

The Prometheus prefix string is built **once** per series at creation and reused on
every update; values are escaped for you.

### Cardinality cap

Pass `maxKids` to a family to bound its distinct label combinations. Combinations
past the cap fold into a single `__over_cardinality_limit__` overflow series rather
than growing memory without bound:

```cpp
auto& fam = collector.subsystem("g")
    .counterFamily<std::uint64_t>("c", "", {"k"}, {} /*const labels*/, /*maxKids=*/2);
fam.labels({"1"});  fam.labels({"2"});   // distinct
fam.labels({"3"});  fam.labels({"4"});   // both -> __over_cardinality_limit__
```

## Native vs observed metrics

Two ways to expose a value:

- **Native (owned) instruments** — `counter()`, `gauge()`, `histogram()`,
  `summary()`. *The metric is the storage*: you increment the atomic directly.
  Prefer this.
- **Observed instruments** — `observeCounter<T>()` / `observeGauge<T>()` wrap a
  value **owned elsewhere** via a reader callback invoked at scrape time. The
  callback must be cheap and thread-safe.

Both appear side by side in `XrdScheduler`: the event tallies are owned counters,
while live scheduler state (thread counts, queue depth) stays a plain `int` and is
surfaced read-only:

```cpp
sched.observeGauge<std::int64_t>("threads", "worker threads")
     .add({}, [this]{ return (int64_t)num_Workers; });        // read at scrape time
```

`.add({labels}, reader)` chains, so one observed family can carry many series:

```cpp
collector.subsystem("ops").observeCounter<std::uint64_t>("total", "operations", {}, {"op"})
    .add({"open"}, [&]{ return open; })
    .add({"read"}, [&]{ return read; });
```

Rule of thumb: use an owned instrument unless the value is a pre-existing
control-flow variable you cannot replace with a counter — then observe it.

## Dynamic series (`*Series`)

When label *values* are discovered at runtime (e.g. remote-reported data in
`xrdmoncollect`), use the get-or-create helpers. They deduplicate the family by
name and are capped at `kDynamicSeriesCap` (8192) to contain untrusted cardinality:

```cpp
auto& sub = collector.subsystem("");
++sub.counterSeries("xrootd_collector_frm_events_total", "frm", {{"server","s1"},{"op","stage"}});
sub.gaugeSeries("xrootd_collector_active", "active", {{"server","s1"}}) = 4;
sub.histogramSeries("xrootd_collector_sz", "sizes", {10,100}, {{"op","read"}}).observe(50);
sub.counterSeries<double>("xrootd_collector_tpc_seconds_total", "seconds", {{"type","pull"}}) += 2.5;
```

`counterSeries<T>()` and `gaugeSeries<T>()` take the value type, as `counter<T>()`
and `gauge<T>()` do: `uint64_t` (the default), `float` or `double` for a counter,
and `double` (the default), `float` or `int64_t` for a gauge. Requesting an
existing name with a different kind or value type throws `std::invalid_argument`.

### Removal of series

A family keeps each series until the process stops, unless the program removes
it. A program which labels its series by a remote name must remove them, or
the series of names which are gone stay in each scrape, and a family at its
cardinality cap stays there.

```cpp
// All the series with this label value, in all the families of the subsystem
sub.removeSeries({{"server", "s1"}});

// The series of one *Series family which had no call since the last sweep.
// Called at a fixed interval, a series stays one to two intervals after its
// last use.
sub.sweepSeries("app_io_bytes_total");
```

- A series which is removed can come back: the next lookup makes it again, at
  zero. A monitoring system takes that as a reset of the counter.
- The overflow series of the cardinality cap is never removed.
- A scrape which runs during a removal is safe. A handle to a removed series
  is not: remove a series only when no thread holds a handle to it. The
  `*Series` functions give a handle for one statement, so a program which uses
  only them, from the thread which also removes, is safe.
- Do not sweep a gauge which is set only when its value changes, or a family
  whose handles the callers keep (`labels()`): they get no lookup.

## Serialization

A `Serializer` is the output seam; families call back into it. Pass one to
`Collector::serialize()`:

```cpp
std::string out;                                   // caller owns and may reuse the buffer
PrometheusTextSerializer ser(out);
collector.serialize(ser);                          // Prometheus exposition text
```

```cpp
OtelJsonSerializer ser(out, "xrootd", {{"service.instance.id", "node-7"}});
collector.serialize(ser);                          // OTLP/JSON, resourceMetrics/scopeMetrics, schema v1.45.0
```

The `PrometheusTextSerializer` is allocation-free in steady state; reuse the same
buffer across scrapes (`out.clear()` between calls). `OtelJsonSerializer` requires
the framing that `serialize()` provides — do not append raw text into the same
buffer.

`MetricSnapshot` collects the registry into a name→value map for non-flat legacy
outputs (e.g. the `<stats>` XML), keyed by the series identity `name{labels}`:

```cpp
MetricSnapshot snap;
collector.serialize(snap);
snap.getInt("xrootd_sched_jobs_total");                       // 7
snap.getInt("xrootd_proc_cpu_seconds_total{mode=\"user\"}");  // labelled series
```

### Multiple registries

`CollectorRegistry` walks every registered `Collector` in one pass (one OTLP
resource each). This is how a plugin such as EOS contributes its own prefixed
`Collector` alongside `xrootd`:

The OTLP output follows the OpenTelemetry semantic conventions, where the text
output follows the Prometheus naming rules:

- **Names.** The parts of a name have dots between them, the unit is in the
  `unit` field and not in the name, and a counter has no `_total`:
  `xrootd_link_bytes_total` is `xrootd.link.bytes` with the unit `By`. A
  Prometheus server which receives OTLP adds the unit and `_total` again, so
  it has the names of the text output.
- **Standard metrics** have the name of their convention:
  `http.server.request.duration`, `process.memory.usage`,
  `process.memory.virtual`, `process.thread.count` and
  `process.unix.file_descriptor.count`. The other `process_*` metrics have no
  name of a stable convention with the same meaning, and keep the general form.
- **Attributes.** A label which is an attribute of the conventions has its
  name with dots (`http.request.method`, `error.type`, `network.io.direction`,
  ...). An attribute without a value is absent.
- **Resource.** `service.name` is the program (`xrootd`, `cmsd`),
  `service.namespace` is the site name (`all.sitename`), `service.instance.id`
  is `metrics.instance`, or the host with the port (and the instance name if
  it is not `anon`), with `service.version` and `host.name`. The global labels
  are attributes of the resource and not of each point; `role` is
  `xrootd.role`.
- **Times.** A cumulative point has the start time of the process.

```cpp
CollectorRegistry::instance().add(myCollector);   // idempotent; destructor auto-removes
CollectorRegistry::instance().serialize(ser, filter);
```

`Collector::serializeBody(ser, filter)` emits without framing and applies a
`GroupFilter` — a predicate on the subsystem name — to select which subsystems appear.

## Configuration interaction

Directives are parsed by `XrdMetrics::Config` (`metrics.*`, plus `all.role`):

| Directive | Meaning | Default |
|-----------|---------|---------|
| `metrics.enable <bool>` | master on/off switch | on |
| `metrics.subsystems [+s] [-s] s …` | per-subsystem filter (see below) | all on |
| `metrics.standard [+g] [-g] g …` | groups of metrics with standard names (see below) | `process` |
| `metrics.label <key> <val>` | extra global label (repeatable) | — |
| `metrics.path <path>` | HTTP endpoint path | `/metrics` |
| `metrics.instance <name>` | `instance` label | hostname |
| `metrics.pushurl <url>` | Pushgateway base URL (`""` = off) | off |
| `metrics.pushinterval <sec>` | Pushgateway period | 30 |
| `metrics.pushjob <name>` | Pushgateway `job` label | `xrootd` |
| `metrics.otelurl <url>` | OTLP/HTTP metrics URL (`""` = off) | off |
| `metrics.otelinterval <sec>` | OTLP push period | 30 |
| `metrics.scrapettl <sec>` | reuse serialized scrape body within TTL (`0` = off) | 10 |
| `metrics.scraperatelimit <n>` | max scrapes/second, else HTTP 503 (`0` = off) | 100 |
| `metrics.requireauth <bool>` | require a credential to scrape `/metrics` | off |
| `metrics.authtoken <token>` | accept `Authorization: Bearer <token>` (`""` = off) | off |
| `metrics.authpassword <pw>` | accept HTTP Basic Auth password (`""` = off) | off |
| `all.role <role>` | source for the `role` global label | — |

The `metrics.scrape*` and `metrics.auth*`/`metrics.requireauth` directives govern
the pull endpoint served by `XrdHttpMetricsExporter`; see that component's README
for the caching, rate-limiting, and authentication behaviour.

`metrics.subsystems` token syntax: `-name` denies a subsystem, `+name` (or a bare
`name`) allows it. When any allow token is present the filter is default-deny —
only listed subsystems are emitted.

### Groups of standard metrics

The metrics of XRootD have the prefix `xrootd_`. Some metrics follow the
convention of another project, so that the dashboards and alert rules of that
project work with XRootD. They have the standard name, without the prefix, and
they are in groups which `metrics.standard` turns on (`name` or `+name`) or
off (`-name`):

| Group | Metrics | Default |
|---|---|---|
| `process` | `process_cpu_seconds_total` (with `process_cpu_user_seconds_total` and `process_cpu_system_seconds_total` for the two parts), `process_resident_memory_bytes`, `process_virtual_memory_bytes`, `process_open_fds`, `process_max_fds`, `process_threads`, `process_start_time_seconds` (names of the Prometheus client libraries) | on |
| `http_server` | `http_server_request_duration_seconds` (OpenTelemetry semantic conventions for HTTP) | off |

A group is not a filter of the output. A component asks
`Config::standardEnabled(group)` one time, when it registers, and makes the
metrics of the group on `GetCollector("")` only if the group is on. With the
group off, the component keeps a null pointer and does no measurement. Use this
pattern for a group:

```cpp
// registration, one time
if (XrdMetrics::Config::Instance().standardEnabled("http_server"))
   family = &XrdMetrics::GetCollector("").subsystem("http_server").histogramFamily(...);

// request path: one test of a pointer; all use of the pointer is behind it
if (auto *f = family.load(std::memory_order_relaxed)) Observe(*f, ...);
```

Keep the pointer private to one function or class, so that no other code can
use it without the test. Do not use this pattern for the `xrootd_*` metrics:
their registration is not optional, and they keep references.

The essential mental model:

> **Registration is unconditional; enable/disable is a serialize-time filter.**

Subsystems always create their families and always update their (cheap, atomic)
counters. `metrics.enable` and `metrics.subsystems` only decide what the exporter
*emits*, via a `GroupFilter` built from `Config::subsystemEnabled()` and handed to
`serialize()`. Disabling a subsystem never removes instrumentation from the code
path, so toggling it has no correctness impact and near-zero cost.

`Config::Load()` is idempotent and runs **early** in daemon startup (e.g.
`XrdConfig.cc`, when the configuration file is parsed). It does not set the
global labels. The daemon calls `Config::ApplyGlobalLabels()` one time at the
**end** of its initialization, after all the protocols and plugins load. Only
then are all the values known: the role is `XRDROLE`, which the file system
(or the cluster manager, for `cmsd`) exports when it loads. The call sets the
program name, the `role` and the `metrics.label` entries on all the collectors
of the process, and freezes them. See the lifetime rule below.

## Initialization and lifetime constraints

- **Global labels are set one time, before the first serialization.** The prefix
  string of every series bakes in the global labels.
  `CollectorRegistry::setGlobalLabels()` (and `Config::ApplyGlobalLabels()`,
  which calls it) builds the prefix of each series that exists again, so a
  component can register its metrics at any time before: the scheduler and the
  ofs statistics are global objects that register before `main()`. A collector
  or a metric which is made later gets the labels when it is made. A second
  call, or a call after the first serialization, returns false and changes
  nothing, because a scrape reads the prefixes without a lock. A plugin must
  not set the global labels; it adds its own labels to its families.
- **A label name is in a series one time.** When a family has a label, const or
  variable, with the name of a global label, its series get the label of the
  family and not the global one. Prometheus refuses a whole scrape for a series
  with a label name two times, and a `metrics.label` of a site must not be able
  to cause that.
- **Respect the nesting.** `Collector` ⊃ `Subsystem` ⊃ Family ⊃ Series; children
  hold back-pointers to parents. Do not create a `Collector` with a shorter lifetime
  than the code registering into it — use `XrdMetrics::GetCollector("xrootd")`
  for process-global metrics.
- **Hold instrument references.** Factory methods return a stable reference to a
  cached instrument; look it up once at registration and keep the pointer/reference.
  Re-looking-up on the hot path defeats the purpose.
- **`CollectorRegistry::instance()` is a leaked singleton** so it outlives static
  `Collector`s during shutdown; a `Collector` unregisters itself in its destructor.
  The collectors which the registry makes are never destroyed.
- **Thread-safety.** Instrument updates are lock-free. Adding a *new* series to a
  family (first `.labels({...})` for a value) takes a brief write lock; scrapes take
  a read lock and serialize a stable snapshot. Observed-metric readers run during a
  scrape and must be cheap and thread-safe.

## Request durations of the server

`xrootd_request_duration_seconds` is a histogram of the time that the server
needs for a request of the xroot protocol. The measurement starts when the
request and its arguments are complete, and it ends when the response is sent.
For a write, the time includes the receipt of the data.

| Label | Values |
|---|---|
| `op` | `open`, `close`, `read` (also `pgread`), `readv`, `write` (also `pgwrite`), `writev`, `sync`, `stat` (also `statx`), `dirlist`, `locate`, `query`, `prepare`, `modify` (`chmod`, `mkdir`, `mv`, `rm`, `rmdir`, `truncate`), `login` (also `auth`), `other` |
| `network_protocol_name` | `xroot` for a request of an xroot client, `http` for a request which XrdHttp makes for an HTTP client |

- The bucket bounds are 50 µs, 100 µs, 250 µs, 500 µs, then 1, 2.5, 5, 10, 25,
  50, 100, 250 and 500 ms, then 1, 2.5, 5, 10, 30 and 60 s. The bounds which the
  semantic conventions advise for an RPC call are a part of them.
- It is a histogram and not a summary, because buckets of many servers can be
  added, and quantiles cannot. For a quantile over all servers, use
  `histogram_quantile(0.95, sum by (op, le) (rate(xrootd_request_duration_seconds_bucket[5m])))`.
- A series exists only after the first request of its class and protocol.
- One HTTP request makes several requests with `network_protocol_name="http"`, for example
  an open, some reads and a close for a `GET`. The histogram has no duration
  for the full HTTP request; `http_server_request_duration_seconds` has it.
- A response of the kind "wait" or "redirect", and an error response, are
  responses: the request is in the histogram.
- The cost for each request is two reads of the monotonic clock and one
  `Histogram::observe()`. There is no lock.

The histogram has only the requests which the server completes on the thread
that received the request. These requests are not in it:

- a read or a write with asynchronous I/O (`xrootd.async`, for a file which the
  client opens with the async flag);
- a read or a write on a bound stream (the parallel streams of `kXR_bind`);
- a checksum request, which a job completes;
- a request that gets the response "wait for response" (`kXR_waitresp`), for
  example an open on a manager that must first find the file;
- a request on a link which fails before the response is complete.

Compare `_count` with `xrootd_ops_total` to see how many requests the histogram
does not have.

## Space of the storage system (`oss`)

The default storage system (`XrdOss`) gives the space which the server uses.
A general tool such as the `node_exporter` gives the space of each mount point
of the host, but it does not know which of them the server exports, and it
does not know the space names.

| Metric | Label | Value |
|---|---|---|
| `xrootd_oss_path_size_bytes` | `path` | size of the file system of an exported path |
| `xrootd_oss_path_free_bytes` | `path` | space of that file system which a user without privileges can use |
| `xrootd_oss_path_inodes`, `xrootd_oss_path_inodes_free` | `path` | inodes of that file system; absent when the file system reports none |
| `xrootd_oss_path_readonly` | `path` | 1 if that file system is mounted read-only |
| `xrootd_oss_space_size_bytes`, `xrootd_oss_space_free_bytes` | `space` | size and free space of all the partitions of a space name (`oss.space`) |
| `xrootd_oss_space_free_contiguous_bytes` | `space` | largest free space of one partition |
| `xrootd_oss_space_partitions` | `space` | number of partitions |
| `xrootd_oss_space_used_bytes` | `space` | bytes in use; only with usage tracking (`oss.usage`) |
| `xrootd_oss_space_quota_bytes` | `space` | quota; only for a space name which has one |
| `xrootd_oss_scan_timestamp_seconds` | — | time of the last complete read of all these values |

- The `path` label is the logical path of the export. Exported paths on the
  same file system give one series, for the first of them, as in the summary
  statistics (`xrd.report`).
- A `statvfs()` call can block without limit on a network file system which
  does not answer. So no value is read at scrape time: one thread reads them
  each 30 s. When that thread is blocked, the values stay as they were, and
  `time() - xrootd_oss_scan_timestamp_seconds` grows. Alert on that age.
- A path whose `statvfs()` fails loses its series until the call works again.
- Only the default storage system has these metrics. A program which turns the
  space scan off (`cmsd`), and a server with another storage system (a proxy,
  Ceph), has none; a manager has `xrootd_cms_space_bytes` for its cluster.

## Grafana dashboards

The dashboards are next to this README, one for each role of a server, so that
a dashboard has no panel without data for its role. Import them in Grafana,
pick your Prometheus data source, then use the **Job** / **Instance** template
variables to scope the panels. Each dashboard lists only the instances which
have its metrics, and a menu at the top goes to the other ones.

| File | Title | Instances | Content |
|---|---|---|---|
| `grafana-server-dashboard.json` | XRootD Data Server | label `role="server"` | requests of the xroot protocol with their durations, file system layer (OFS), storage space (OSS), connections, scheduler, buffers, process, configuration |
| `grafana-http-dashboard.json` | XRootD HTTP | servers with XrdHttp | HTTP requests and responses; the standard metrics of the group `http_server` |
| `grafana-proxy-dashboard.json` | XRootD Proxy | servers with the proxy storage system | opens and closes at the origin, then the rows of a server |
| `grafana-cache-dashboard.json` | XRootD Cache | servers with the disk cache | bytes by source, hit ratio, files and space of the cache, then the rows of a proxy |
| `grafana-cluster-dashboard.json` | XRootD Cluster Manager | daemons with cluster metrics (`cmsd`) | nodes, selections, lookups, space and state of the cluster |
| `grafana-node-dashboard.json` | XRootD Server and Node | all | the resources of xrootd beside the resources of its node; it also needs the Prometheus `node_exporter` of the same host |

Two rows need a configuration which a server of the role can be without, and
say so in their title: the space names need `oss.space`, and the standard HTTP
metrics need `metrics.standard http_server`.

A `cmsd` serves its metrics, and pushes them, only when its configuration
loads the HTTP protocol with the metrics handler, on a port of its own:

```
if exec cmsd
   xrd.protocol http:3313 libXrdHttp.so
   http.exthandler metrics +notls libXrdHttpMetricsExporter.so
fi
```

The test `tests/end-to-end/monitoring/dashboards-server.bats` starts a server
of a role and checks that it has a series for each metric of the dashboard of
the role. The test of the cluster dashboard is in `metrics-cluster.bats`.

The node dashboard shows the CPU, memory and network share of xrootd, the file
I/O of xrootd beside the disk I/O, the connections, the file descriptors, and
the load, pressure, devices and file systems of the node. The server does not
export the metrics of the node itself.

It joins the two sources on the host name, which it takes
from the `instance` label of each one (the part before the port). Thus the
`instance` label of the xrootd target and of the node_exporter target must have
the same host name, for example `host.example.org:8443` and
`host.example.org:9100`. Use the variable **Job of the node_exporter** when
other jobs of the same Prometheus have `node_*` metrics.

(Metrics from the separate `xrdmoncollect` daemon have their own dashboards
under `src/XrdApps/XrdMonCollect/`.)

## Where to look

- Instruments: `XrdMetricsInstrument.hh` · Families: `XrdMetricsFamily.hh`
- Registry (Collector/Subsystem/CollectorRegistry): `XrdMetricsRegistry.hh`
- Labels: `XrdMetricsLabels.hh` · Serializers: `XrdMetricsSerializer.hh`
- Configuration: `XrdMetricsConfig.hh`
- Worked examples: `tests/unit/XrdMetrics/` and `tests/unit/XrdPfc/XrdPfcMetrics.cc`
