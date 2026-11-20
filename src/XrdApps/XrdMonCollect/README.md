# xrdmoncollect

`xrdmoncollect` reads XRootD detailed-monitoring UDP packets (the
`xrootd.monitor` streams), correlates the **`f` (file-stats) stream** against
the user dictionary, and writes **one JSON document per completed file operation**
(file close). The output is line-delimited JSON (NDJSON), the OpenSearch
`_bulk` format, or OTLP/JSON, suitable for ingestion into OpenSearch /
Elasticsearch, an OpenTelemetry collector, Loki, and so on.

This is the document-oriented half of the XRootD monitoring story. A companion
aggregate sink exposes bounded-cardinality Prometheus metrics over the same
decoded stream (see [Aggregated metrics](#aggregated-metrics-prometheus)); the
native server-side metrics live in the `XrdMetrics` component.

**See also.** This file explains *why the collector behaves as it does*.
[`DEPLOY.md`](DEPLOY.md) is the site deployment guide — which config lines to
write, and how to stand up the backend behind them.
[`NETWORK_TUNING.md`](NETWORK_TUNING.md) owns host, kernel, NIC and socket
tuning for minimizing UDP loss. `man 8 xrdmoncollect` is the option reference.

## Architecture

`xrdmoncollect` has **one blocking boundary and N shedding ones**, and knowing
which is which is most of the design.

Between the socket and the decoder the hand-off **blocks**: the producer there
is the kernel, and a monitoring datagram it drops is gone for good. Between the
decoder and each sink the hand-off **never blocks**: the producer is our own
decoder and the consumer is somebody else's HTTP endpoint, so a queue that fills
sheds its oldest bodies and counts them. That asymmetry is what lets a site feed
a central WLCG collector without the central collector — when it goes down —
being able to take the site's own monitoring with it.

```mermaid
flowchart TB
  classDef thread fill:#e8ecff,stroke:#334
  classDef queue  fill:#fff5d6,stroke:#886
  classDef ext    fill:#e8f5e8,stroke:#383

  UDP(["UDP datagrams<br/>--udp-port"]):::ext
  XSHV(["XSHV frames<br/>--tcp-port"]):::ext

  RX["RECEIVER<br/>the main thread"]:::thread
  ACC["TCP ACCEPT"]:::thread
  CONN["TCP CONNECTION<br/>one per shoveler, up to 512"]:::thread

  PIPE[["recvPipe (XrdMonPipe)<br/>--queue-depth batches<br/>recycling, BLOCKS"]]:::queue

  SER["SERIALIZER<br/>sole owner of XrdMonDecode<br/>decode, correlate, emitDoc<br/>file and --forward written inline<br/>ReapServers, MemoryTick, flush"]:::thread

  QA[["SinkQueue<br/>16 bodies AND qBytes<br/>drops oldest"]]:::queue
  QB[["SinkQueue<br/>16 bodies AND qBytes<br/>drops oldest"]]:::queue
  QC[["SinkQueue x2<br/>logs, traces"]]:::queue

  SA["SINK THREAD<br/>opensearch 'default'"]:::thread
  SB["SINK THREAD<br/>opensearch 'central'"]:::thread
  SC["SINK THREAD<br/>otlp 'default'"]:::thread

  FILE(["file / stdout"]):::ext
  FWD(["--forward host:port"]):::ext
  ES1(["OpenSearch _bulk"]):::ext
  ES2(["OpenSearch _bulk"]):::ext
  OT(["OTLP /v1/logs<br/>OTLP /v1/traces"]):::ext
  CACHE(["--cache-dir<br/>one directory per destination"]):::ext

  EXP["METRICS EXPORTER<br/>--metrics-port"]:::thread
  SCI["SCITAGS REFRESHER<br/>--scitags"]:::thread

  UDP --> RX
  XSHV --> ACC --> CONN
  RX ==> PIPE
  CONN ==> PIPE
  PIPE ==> SER
  SER --> FILE
  SER --> FWD
  SER --> QA
  SER --> QB
  SER --> QC
  QA --> SA
  QB --> SB
  QC --> SC
  SA --> ES1
  SB --> ES2
  SC --> OT
  SA -. on failure .-> CACHE
  SB -. on failure .-> CACHE
  SC -. on failure .-> CACHE
  SCI -. registry swap .-> SER
  SER -. counters .-> EXP
```

Thick edges block; thin edges shed. The same picture with the details filled in:

```text
                       xrdmoncollect (collector mode)

 UDP :--udp-port ──┐   recvfrom(), 1 s SO_RCVTIMEO
                   ▼
        ┌──────────────────────┐   batch closes on --flush-count packets,
        │ RECEIVER (main)      │   --flush-secs, or the byte budget
        └──────────┬───────────┘
                   ║
 XSHV :--tcp-port  ║  recvPipe: XrdMonPipe<Batch>, --queue-depth batches
        ┌──────────╨───────────┐   bounded · recycling · BLOCKS the producer
        │ TCP ACCEPT           │   (the only backpressure in the process)
        │ + TCP CONNECTION ×N  │═══════════════════╗
        │   (up to 512)        │                   ║
        └──────────────────────┘                   ▼
                              ┌──────────────────────────────────────────┐
                              │ SERIALIZER   takeFor(1000 ms)            │
                              │  sole owner of XrdMonDecode              │
                              │  · decode + correlate                    │
                              │  · emitDoc(): filter → documents_total   │
                              │      → tree sink (OTLP batch)            │
                              │      → text sink (one XrdMonDump)        │
                              │  · file/stdout and --forward: INLINE     │──▶ file
                              │  · on each 1 s idle wake:                │──▶ --forward
                              │      ReapServers (60 s)                  │
                              │      MemoryTick  (15 s, RSS loop)        │
                              │      flush()     (coalescing)            │
                              └──────────────────┬───────────────────────┘
                                                 │ XrdMonSinkQueue: 16 bodies
                                                 │ AND qBytes · never blocks ·
                                                 │ drops the OLDEST, counted
                ┌────────────────┬───────────────┴────────┬────────────────┐
                ▼                ▼                        ▼                ▼
        ┌───────────────┐┌───────────────┐        ┌───────────────┐┌───────────────┐
        │ SINK THREAD   ││ SINK THREAD   │        │ SINK THREAD   ││ SINK THREAD   │
        │ opensearch    ││ opensearch    │        │ otlp          ││ otlp          │
        │  "default"    ││  "central"    │        │  "default"    ││  "wlcg"       │
        │ 1 queue       ││ 1 queue       │        │ 2 queues:     ││ 2 queues:     │
        │ POST /_bulk   ││ POST /_bulk   │        │  logs+traces  ││  logs+traces  │
        └───────┬───────┘└───────┬───────┘        └───────┬───────┘└───────┬───────┘
                └────────────────┴──── on failure ────────┴────────────────┘
                     XrdMonDiskCache (--cache-dir): spill, then replay
                     oldest-first, at most 64 bodies per wake-up.
                     One directory per destination; OTLP gets two.

   off the data path, both optional:
        ┌──────────────────────────┐   ┌──────────────────────────┐
        │ METRICS EXPORTER         │   │ SCITAGS REFRESHER        │
        │ --metrics-port           │   │ --scitags <url>          │
        │ AF_INET only, ignores -b │   │ --scitags-refresh        │
        │ one connection at a time │   │ (the only decoder mutex) │
        └──────────────────────────┘   └──────────────────────────┘
```

In shoveler mode (`--shovel`) the same receiver feeds a sender thread instead of
a decoder, and nothing between them is decoded, correlated or serialized:

```text
 UDP ─▶ RECEIVER (main) ═recvPipe═▶ SENDER ──XSHV/TCP──▶ central --tcp-port
                                       └─▶ spool under --cache-dir (--spool-max)
```

### Threads

| Thread | How many | Blocks on | Owns exclusively | Stopped by |
|---|---|---|---|---|
| Receiver | 1 — the main thread | `recvfrom` (1 s `SO_RCVTIMEO`), `recvPipe.acquire` | the UDP socket, the batch in progress | `SIGINT`/`SIGTERM` (handlers installed **without** `SA_RESTART`, so `recvfrom` is interrupted) |
| TCP accept | 0 or 1 (`--tcp-port`) | `accept` (1 s timeout) | the XSHV listening socket | `XrdMonTcpServer::Stop()` |
| TCP connection | 0…512 | `recv` (1 s timeout) | one shoveler connection | `Stop()`, joined **before** the pipe closes |
| **Serializer** | exactly 1 | `recvPipe.takeFor(1000)` | **all** of `XrdMonDecode`; the output file; the `--forward` socket; both output accumulators | `recvPipe.close()` |
| Sink | **1 per destination** | its `XrdMonSinkQueue`, then `curl_easy_perform` | its curl handle, retry state and disk cache(s) | its queue closing, then a 20 s grace and `Cancel()` |
| Metrics exporter | 0 or 1 (`--metrics-port`) | `accept` (1 s timeout) | the metrics socket | `exporterStop` |
| SciTags refresher | 0 or 1 (`--scitags <url>`) | `sleep` | nothing | `scitagsStop` |

A collector with one OTLP destination and `--metrics-port` therefore runs
**four** threads. Note that the unit of parallelism is the *destination*, not
the sink *kind*: two OpenSearch endpoints get two threads, and a single OTLP
destination gets one thread draining **two** queues (logs and traces, which
replay to different endpoints and so must cache apart).

Because the serializer is the sole decoder, correlation state needs no locking.
The one exception is the SciTags registry, which the refresher thread swaps
under a mutex while the decoder reads it. Counters the exporter thread reads
are `XrdMonPublished<T>` — single-writer relaxed atomics, so the decode path
keeps its plain increments and the scrape never tears a value.

### Pipeline stages

1. **Receiver** — the main thread. It does nothing but drain the UDP socket into
   pooled packet batches and hand them to the serializer through a bounded
   recycling queue. The kernel receive buffer is enlarged (`--rcvbuf`, default
   16M) and the queue is generously sized (`--queue-depth`, default 64). To
   prioritise *not losing packets* the receiver applies **backpressure** — it
   waits for a free batch rather than dropping — and combined with the large
   socket buffer it effectively never has to wait. This is the **only** place
   the collector applies backpressure; everything downstream sheds instead.
   With `--tcp-port`, the TCP connection threads are additional producers into
   the same queue: each frame carries the datagram's original source address, so
   the decoder cannot tell the two transports apart.
2. **Serializer** — a single thread that owns the `XrdMonDecode` instance
   exclusively. It decodes and correlates every packet and then funnels every
   finished document through `emitDoc()`, which applies the `[filter]` rules,
   counts `documents_total`, and offers the document to the two sinks: the *tree*
   sink (the OTLP batch, which re-encodes it) and the *text* sink (one
   serialization, shared by the file, `--forward` and OpenSearch `_bulk`
   consumers). The file and `--forward` sinks are written **inline on this
   thread**, so a wedged forward consumer costs decode time — bounded only by
   that sink's 2 s send timeout. The thread waits with a **timeout** rather than
   blocking, so housekeeping runs on the wall clock and not on packet arrival:
   `ReapServers()` every 60 s, `MemoryTick()` every 15 s, and `flush()` on every
   wake. A collector whose servers have gone quiet is exactly the one that most
   needs its idle incarnations reclaimed. (An *incarnation* is one boot-session
   of a server, in the term of the monitoring reference: the time between two
   starts, identified by `stod`, the start time in each packet header.)
3. **Sink threads** — one per configured destination. Each takes a body from its
   own queue and performs the blocking POST, so neither decoding nor reception
   ever waits on the network. Idle time is spent replaying the disk cache.

### Flow control and queues

Two different queues, with deliberately opposite policies.

**`XrdMonPipe<T>`** (`XrdMonPipe.hh`) carries packet batches from the receiver
(and the TCP connection threads) to the serializer: bounded at `--queue-depth`
batches, buffer-recycling (`acquire`/`submit` on the producer side,
`take`/`takeFor` on the consumer, `recycle` to return an emptied buffer), and
**blocking** — a producer with no free batch waits. A batch is submitted when it
reaches `--flush-count` packets, `--flush-secs` of age, or a byte budget derived
from `--max-memory`.

**`XrdMonSinkQueue`** (`XrdMonSinkQueue.hh`) carries serialized bodies from the
serializer to one sink thread. It **never blocks the producer**. It is bounded
in *bodies* (16) and, unlike its predecessor, also in *bytes* — bodies range
from a few kilobytes to several megabytes, so a count alone bounds nothing, and
these bytes are charged to the RSS `--max-memory` caps. When it is full the
**oldest** body is dropped and counted in
`xrootd_collector_post_overflow_total{destination}` /
`otlp_overflow_total{destination}`, kept apart from the sink's own drop counter
because the two mean different things to an operator: an overflow says the
destination cannot keep up, a post-failure drop says "configure a disk cache".
A body larger than the entire byte budget is queued alone rather than dropped.

The byte budget is one budget split evenly, not a per-destination allowance:

```
nQueues = (OpenSearch destinations) + 2 × (OTLP destinations)
qBudget = --max-memory / 32          (32 MiB when --max-memory is 0)
qBytes  = max(4 MiB, qBudget / nQueues)
```

So **adding a destination divides the budget rather than doubling the
footprint**. The 4 MiB floor is the exception: past eight queues at the 1G
default the floor wins and the total does grow, which is the point at which a
site fanning out very widely should raise `--max-memory` deliberately.

**Coalescing.** The old blocking pipe throttled the serializer, and that had the
incidental effect of *batching*: a consumer slower than the input received
fewer, larger bodies. Without it, that consumer would receive a stream of small
ones of which its queue then drops all but the last few — more POSTs, less data
delivered. So `flush()` holds the accumulated body until any one of:

- some destination has drained what it already holds (an empty queue **and** a
  clear `busy` flag — "queue empty" is not "destination idle", because the body
  it is working on has already been taken);
- `kCoalesceSecs` (2 s) have passed, so nothing is ever held indefinitely;
- the accumulator has reached `kCoalesceBytes` (= `qBytes`) — time alone bounds
  nothing, since a burst can build tens of megabytes inside two seconds, and
  this is memory in neither the correlation state nor the output queues;
- the RSS control loop asks for a release (see [Correlation
  state](#correlation-state)). Giving up an accumulator costs a POST that was
  going to happen anyway, whereas evicting costs correlation — so this is the
  first thing tried when the process is over its cap.

A destination that is keeping up always has an empty queue, so nothing is ever
held on a healthy collector.

The file and TCP-forward sinks are written synchronously in the serializer, so a
document they cannot absorb is **dropped and counted** (`fwd` drops while the
forward consumer is down); the HTTP sinks instead **cache-or-drop** (below).
`--forward` is the one sink with no queue, no thread and no disk cache, and it
still drops on backpressure with only a rate-limited warning.

### Shutdown

The order matters, and each step depends on the one before it:

1. `STOPPING=1` to systemd.
2. Stop the TCP server — accept thread joined, every connection socket shut
   down, every connection thread joined. This must precede the next step,
   because those threads are producers into the receive pipe.
3. Close the receive pipe. The serializer drains what is left, does a final
   forced `flush()`, and closes every sink queue.
4. Join the serializer. Only now is the correlation state quiescent, so this is
   where `--state-file` is written. The collector logs the number of entries
   and the time that the save took.
5. Give every sink 20 s to deliver what it holds. They drain **in parallel**, so
   the wait is the slowest destination and not the sum of them.
6. Cancel whatever is still in flight — a curl progress callback aborts the
   POST, so an endpoint that black-holes packets cannot hold the process for
   its whole retry ladder and then be SIGKILLed part way through. Join.
7. Join the metrics exporter and SciTags threads.

The bundled unit allows for this with `TimeoutStopSec=45`: the 20 s grace, plus
margin for the drain and the state snapshot. A SIGKILL here costs the snapshot,
which is what makes the next start a cold one.

The state file is JSON Lines: a header line (format version, save time,
statistics), then a line for each server incarnation with a line for each of
its entries after it, then an end line. The collector writes and reads it one
line at a time, so a restart needs no memory beyond the state itself: the
memory limit of the service does not have to leave room for a second copy.
A file without its end line (the save did not complete) or with a damaged line
is discarded, and the collector starts with an empty state. Use `jq -c` or
`grep '"kind":"user"'` to look into a file; the collector removes it when it
starts, so copy it first.

### Correlation state

Decode state is kept **per server incarnation**, keyed by the sender address
plus the server start-of-day time (`src|stod`), so concurrent XRootD versions on
one host and restarts are separate incarnations. Each incarnation holds the
`u`/`d`/`i` (user, path, appinfo) dictionaries, the `T`/`U` (token, SciTags)
maps, and the **open-file table**. A file close is correlated by looking up its
`fileID` in that table to recover the LFN, open size, user, and open timestamp,
then joining the user dictionary to produce **one file operation document** per close
(see `XrdMonDecode.{hh,cc}`, the `Server` struct and `ServerFor`).

Only the `t` stream refers to the dictid of a `d` record. Thus, the collector
keeps the `d` dictionary only with `--traces`, and it drops each path at the
`t`-stream close of its file.

State is bounded so it cannot grow without limit when a close or disconnect is
lost (dropped datagram, crash, restart — the server never reuses a dictid within
an incarnation):

- `--max-memory` (default 1G; `0` = unbounded) caps the **total resident memory
  of the process**. Once per control tick the collector reads its own RSS and
  steers the budget the correlation state may occupy: it grants more while there
  is measured headroom, holds station in the top eighth of the cap, and lowers
  the budget above it, where **LRU-eviction** takes the cold entries first.
  Recency protects a genuine long-running operation: each in-flight `xfr`
  snapshot and each reference of a session by a close promotes the entry, so a
  file left open for a day survives while memory allows.

  So a healthy collector settles at roughly **seven eighths of the cap**, and
  the remaining eighth is deliberate slack — the loop samples every 15 seconds,
  and a burst can add a great deal between two samples. **Set `--max-memory`
  *to* the memory you are willing to give the collector**, not below it: the
  reserve is already built in, and budgeting for it twice is what leaves memory
  unused.

  Nothing in the loop assumes how much real memory a charged byte costs. It
  grants a conservative fraction of the headroom it can see and lets the next
  sample correct it, so it converges on the same place whether this workload's
  entries are cheap or expensive. The budget also only rises while the state is
  actually pressed against it — an allowance far above what is held is not a
  constraint, and building one is how a burst fills it between two samples.

  This is **best-effort, not a guarantee**. Only the correlation state can be
  evicted — the receive queue, the pending output bodies and memory the
  allocator has freed but not returned are not. The budget therefore has a floor
  below which correlation would stop working; being over the cap with the budget
  already there is reported by `memory_floored_total` and a log line rather than
  pursued until no state is left. The only hard cap is a cgroup limit
  (`MemoryMax=`).

  > **⚠ Upgrading:** the collector now *uses* the allowance it is given. Before,
  > the budget was pinned at a fixed eighth of `--max-memory` and the process
  > never came near the rest, so a deployment whose cgroup `MemoryMax=` equalled
  > (or undercut) `--max-memory` survived only by accident. **Raise the cgroup
  > limit above `--max-memory` — 1.5× is the usual figure — before deploying
  > this.** The collector warns at start-up when it can read a limit at or below
  > its own cap. Expect resident memory to rise on upgrade; that is the fix.
  >
  > This knob also once bounded an *estimate of the correlation state alone*,
  > and that estimate ran 4-8x below the memory actually used, with a 256M
  > default. A value carried over from then caps far less than intended.
- `--max-entries` adds an optional hard entry-count backstop (off by default).
  It bounds a count rather than a quantity of memory, so it is independent of
  `--max-memory` and applies whether or not the memory cap is in use.
- A server that starts again ends its old incarnation at once. The collector
  knows the server by its id (`sID`, a hash of the site, host, port, instance
  and program names, which the `=`, `f`, `t`, `r` and binary `g` records
  carry) and by its source address. When a packet with a known id comes from
  the same address with a newer `stod`, the collector drops all the state of
  the older incarnation: its dictids have no meaning any more, and the old
  process sent no close or isDisc records.
- `--server-ttl` (default 86400s; `0` = never) reclaims whole incarnations idle
  past the TTL, so the incarnations of a server that does not come back, or
  that comes back with another configuration, do not accumulate. Reaping the last incarnation of a sender also parks its
  `files_open`, `sessions_open` and `server_info` series at zero and recounts
  `servers{cluster}`, so a restarted server does not strand a nonzero series.
- A client disconnect sweeps that user's open-file entries whose close was
  never seen (the server reports a session's closes before its `isDisc`, so a
  leftover entry means the close record was lost). Swept entries are counted
  in `xrootd_collector_stale_opens_total{cluster,server}`.
- `--user-ttl` (default 300s; `0` = never) drops a user entry that long after
  its disconnect was reported. The entry outlives the disconnect only so a
  straggling close can still resolve its identity against it; past that it is
  dead weight. The window runs from the disconnect and stragglers do not extend
  it, so the lifetime is predictable.

  It is **on by default because it is safe by construction**: a server reports a
  session's closes before its `isDisc`, so a record naming a session after its
  disconnect is already an anomaly. Without it, the only things that ever
  reclaim a finished session are memory pressure and `--server-ttl` a day later
  — which is how a collector comes to hold hundreds of thousands of spent
  sessions against a few thousand open files. Watch the split in
  `state_entries{kind}`: `users` far above `files` is that shape.
- `--user-idle-ttl` (default 21600s = 6h; `0` = off) drops a *still-connected*
  user entry untouched for that long and holding no open files. It covers the
  session whose isDisc record was lost entirely — what `--file-ttl` does on
  the file side.

  Unlike the grace above, **this one is a guess**, which is why it is long and
  why it never takes an entry mid-operation: an idle-but-connected client is
  legitimate and looks identical to a leaked one. Set too low it is destructive
  rather than merely lossy — a live session whose entry is gone reaches its
  disconnect with no identity to resolve against, and is reported as an *instant*
  with `xrootd.session.start_time_source` = `disconnect` and a zero-second
  observation in `session_duration_seconds`. The two series that say so are
  `expired_users_total{reason="idle"}` and
  `session_starts_total{source="disconnect"}`; read them together.

  Both TTLs count in `xrootd_collector_expired_users_total{cluster,server,reason}`,
  where `reason` is `disconnected` or `idle`.
- `--file-ttl` (default `0` = off) expires open-file entries untouched for the
  given period, covering leaks whose disconnect was also lost. It only applies
  to servers that report isXfr records (`xfr` on `xrootd.monitor
  fstat`), where a live operation refreshes its entry every interval — so a
  long-running operation is never mistaken for a leak. Set it to at least 3× the
  server's xfr reporting period (`xfr count × flush interval`).

The consequences of eviction/loss for the *output* (orphan closes, documents
missing a field) are covered under [Limitations](#limitations).

### Serialization

Every document — the per-file close records, `session`,
`server_ident`, `frm`, `redirect`, the `t`-stream traces and `gstream` — shares
one OpenTelemetry-aligned schema: a process-level `resource` object and an
event-level `attributes` object, both keyed by dotted semantic-convention names
(with XRootD/WLCG-specific fields under the `xrootd.*` vendor
namespaces). There is no top-level `type` field: the record kind is the
top-level `eventName` (the OTLP LogRecord EventName field, its semconv home
since the `event.name` attribute was deprecated), duplicated as
`attributes["event.name"]` because Loki only exposes *attributes* as
queryable structured metadata ([grafana/loki#19260](https://github.com/grafana/loki/issues/19260));
the attribute can be dropped once Loki surfaces the field. This one in-memory
shape is then framed differently per wire sink.

**A document is serialized at most once, and only if something consumes text.**
The decoder builds each document as a JSON tree and offers it two ways: as the
tree, to consumers that re-encode it (the OTLP batch), and as text, to consumers
that want the serialization (the file, OpenSearch and forward sinks). The text
sink is installed only when one of the latter exists, so an OTLP-only collector
never serializes a document at all, and one with OpenSearch serializes it once
and parses nothing.

The event names the operation, not the stream it came from:

| `eventName` | Record |
|---|---|
| `xrootd.read` / `xrootd.write` | a file close, named by whether it carried write bytes |
| `xrootd.open`, `xrootd.clone`, `xrootd.close`, `xrootd.read`, `xrootd.write`, `xrootd.unknown` | an operation that failed without producing a close, named by the error category |
| `xrootd.redirect` | a redirect (`--redirects`) |
| `xrootd.session` | a client's session rollup (`--sessions`) |
| `xrootd.io.read`, `.write`, `.readv`, `.open`, `.close`, `.disconnect`, `.appid` | per-I/O trace detail (`--traces`) |
| `xrootd.gstream` | a plugin g-stream record (`--gstream`) |
| `xrootd.frm` | a File Residency Manager stage/migrate/purge record |
| `xrootd.server_ident` | a server identity announcement |

The first three families are the *concluded operations*, and they are the only
documents carrying `xrootd.operation.state` — so the presence of that attribute
selects them as a group, which is what a dashboard wants when it does not care
which operation concluded.

#### OpenSearch `_bulk`

The `_bulk` framing (`XrdMonOpenSearch::Add`) emits, per document, an
action/metadata line followed by the source line:

```
{"index":{"_index":"xrootd-file-ops"}}
{"resource":{…},"attributes":{"event.name":"xrootd.read",…}}
```

A rolling index uses the `index` action (an upsert); a **data stream** uses the
`create` action instead (`--os-datastream`; data streams reject `index`). Bodies
are POSTed to `<url>/_bulk` with `Content-Type: application/x-ndjson`. A store
that expands dotted field names (such as OpenSearch) indexes each key as a nested
field (`attributes.file.path`, `resource.server.address`); the committed
[`opensearch-template.json`](opensearch-template.json) maps these for that sink.

#### OTLP / JSON

The OTLP encoder (`XrdMonOtlp.cc`) re-encodes the nested `resource`/`attributes`
objects into the strict OTLP `resourceLogs`/`resourceSpans` envelope with typed
`KeyValue` arrays (`toKeyValues` / `toAnyValue`: 64-bit integers as strings per
the proto3-JSON mapping, nested objects/arrays as `stringValue`). Records are
grouped by resource (one group per server incarnation), and classified as
**logs** (the default) or **spans** (documents that carry a `kind`, produced with
`--spans`). Logs POST to `<url>/v1/logs`, spans to `<url>/v1/traces`; the
log/span envelope fields (severity, times, trace/span ids, name/kind/status) pass
through since they are already OTLP-shaped, and the record's event name rides
in the LogRecord `eventName` field with a matching human-readable `body`:

```json
{"resourceLogs":[{
  "resource":{"attributes":[{"key":"service.name","value":{"stringValue":"xrootd"}}, …]},
  "scopeLogs":[{"scope":{"name":"xrdmoncollect"},
    "logRecords":[{"timeUnixNano":"…","severityNumber":9,
      "eventName":"xrootd.read",
      "body":{"stringValue":"xrootd.read"},
      "attributes":[{"key":"file.path","value":{"stringValue":"/store/…"}}, …]}]}]}]}
```

#### Sink comparison (OpenSearch vs OTLP)

Both sinks are fed the **same in-memory document** (`XrdMonDecode` builds one
`resource`/`attributes` object per event; `XrdMonOpenSearch::Add` frames it
verbatim, `XrdMonOtlpBatch::add` re-encodes that identical object). No
monitoring field reaches one sink but not the other — every stream field the
decoder captures (see [WLCG field mapping](#wlcg-field-mapping)) lands in a
single canonical document *before* either sink runs, so the choice of backend
(OpenSearch/Loki/Tempo) never changes which information is available. The
sinks differ only in wire encoding:

| Aspect | OpenSearch `_bulk` | OTLP / JSON |
| :-- | :-- | :-- |
| Field content | The full canonical document | The same fields, re-encoded (equivalent) |
| `resource` / `attributes` | Nested JSON objects with dotted keys | `KeyValue` arrays (`{"key","value"}`) |
| 64-bit integers | JSON numbers | Strings (proto3-JSON `intValue`) |
| Nested objects / mixed arrays (e.g. `xrootd.gstream.data`) | Preserved as nested JSON, queryable | Flattened to a JSON `stringValue` |
| Scalar arrays (e.g. `user.roles`) | JSON array | `arrayValue` of typed values |
| Envelope fields (`timeUnixNano`, `severityNumber`, `traceId`, `spanId`, `eventName`) | Top-level document keys | Native OTLP LogRecord/Span fields |
| `@timestamp` (ISO) / `scope` | Included (ISO convenience copy) | Omitted (redundant with `timeUnixNano`; scope is fixed to `xrdmoncollect`) |
| `eventName` | Document key + `attributes["event.name"]` | LogRecord `eventName` + `body` + `attributes["event.name"]` |
| Grouping | One document per event | Records grouped by resource (server incarnation) |
| Spans (`--spans`) | Emitted as ordinary documents (carry `kind`) | Split out to `/v1/traces` as OTLP spans |
| Endpoint / content-type | `<url>/_bulk`, `application/x-ndjson` | `<url>/v1/logs`+`/v1/traces`, `application/json` |

The one practical asymmetry is queryability of *nested* values: a structured
`xrootd.gstream.data` payload stays a nested object in OpenSearch but becomes a
JSON string under OTLP (a deliberate flat-export choice — the data is retained,
not dropped). All flat `xrootd.*`/semconv fields are equally queryable
in both.

### Durability and offline caching

When an HTTP receiver is offline or returns errors, the sink thread first
**retries in place**: transient failures (a network error, HTTP 429, or any 5xx)
are retried up to four times — five attempts in all — each with a 30 s timeout
and 1 s, 2 s, 4 s, 8 s of backoff between them, so a body that is going to fail
takes about 165 s to say so. If a body still cannot be delivered:

- With `--cache-dir`, it is **spooled to disk** (`XrdMonDiskCache`): written to a
  `<name>.tmp` file and then atomically renamed to
  `<13-digit-epoch-ms>-<6-digit-seq>.ndjson`. Cached bodies are replayed
  **oldest-first** once the sink recovers, and any files left by a previous run
  are replayed on **startup** (init scans the directory in lexical — i.e.
  chronological — order and discards stale `.tmp` partials). The cache has **no
  size limit** — `--spool-max` bounds the shoveler's frame spool and nothing
  else — so the filesystem is the bound, and filling it is the failure mode.
  Size it for the longest backend outage you must survive, and alert on
  `post_cache_bytes` against the free space (see `DEPLOY.md` §18.1).
- Without `--cache-dir`, the body is **dropped and counted**.

A **permanent rejection** is handled differently: when the endpoint answers with
any other 4xx (it understood the request and refused it — a Loki timestamp or
label validation error, an OpenSearch mapping conflict, a blocked index),
retrying can only fail the same way, so the body is **quarantined** instead of
cached. It is kept beside the backlog as a `*.rejected` file — never replayed,
ignored on restart — and one log line reports the endpoint's **full response
text**, which names the exact failure. Because replay is strictly oldest-first,
this is what keeps a single refused body from permanently blocking every body
queued behind it. Without `--cache-dir` the body is dropped, as above, but the
log line is still emitted in full.

A `_bulk` response that reports **per-item** failures is not a rejection: the
rest of the body was indexed, so re-posting it would duplicate what got through.
It is logged as a warning and the body is considered delivered.

Every destination caches **separately** — each recovers on its own schedule —
and so do OTLP logs and traces, since they replay to different endpoints. The
destination named `default` keeps the original layout, so an upgrade orphans
nothing:

```
<cache-dir>/
├── 1751450432000-000000.ndjson         # OpenSearch "default" _bulk bodies
├── 1751450432500-000001.ndjson
├── os-central/                         # [opensearch "central"]
│   └── 1751450433100-000000.ndjson
├── otlp-logs/
│   ├── 1751450433000-000000.ndjson     # OTLP "default" /v1/logs bodies
│   └── 1751450433100-000001.ndjson.rejected   # quarantined: endpoint refused it
├── otlp-traces/
│   └── 1751450433200-000000.ndjson     # OTLP "default" /v1/traces bodies
├── otlp-wlcg-logs/                     # [otlp "wlcg"]
└── otlp-wlcg-traces/
```

A destination that has a cache does **not** retry a live POST: its retry count
is set to zero, so it makes one attempt, fails fast and spills to disk. The
ladder above lives on the replay path only, where its backoff is also what paces
the drain. Holding a body for the length of that ladder while the queue behind
it overflows is worse than writing it to a cache that is working.

Health signals to watch (with `--metrics-port`), all labelled by `destination`:
`xrootd_collector_post_cache_files`/`_bytes` (current backlog),
`xrootd_collector_post_cache_stored_total`/`_replayed_total`,
`xrootd_collector_post_cache_rejected_total` (bodies the cluster permanently
refused), and `xrootd_collector_post_dropped_total`; the OTLP sink has the
analogous `otlp_cache_*` / `otlp_dropped_total` series. Any growth on a
`*_cache_rejected_total` deserves a look at the collector log and the
`*.rejected` files it names — nothing else will replay them.

### Shoveler mode (reliable TCP transport)

UDP is fine on the loopback or a quiet LAN, but when the collector sits far
from the packet sources (a central collector for a large or distributed
cluster), loss on the long-haul UDP leg becomes non-negligible — visible as a
climbing `xrootd_collector_packets_lost_total`. The fix, modeled on the OSG
shoveler, is to keep the UDP hop local and relay the datagrams over TCP: run
one `xrdmoncollect --shovel` next to every daemon and point the daemons'
`xrootd.monitor ... dest` at it; the shoveler encapsulates each datagram
(together with its original source address) and streams it to the central
collector's `--tcp-port`, which re-injects it into the normal pipeline as if
it had arrived by UDP:

```
 node A ─ xrootd/cmsd ─ UDP ─▶ xrdmoncollect --shovel ──┐(TCP, XSHV frames)
 node B ─ xrootd/cmsd ─ UDP ─▶ xrdmoncollect --shovel ──┤
 node C ─ xrootd/cmsd ─ UDP ─▶ xrdmoncollect --shovel ──┤
                                                        ▼
                                central xrdmoncollect --tcp-port [-p ...]
                                  (decode, correlate, sinks as usual)
```

Because every frame carries the datagram's **original source address**, the
central collector attributes packets to the emitting daemon — per-server
incarnation state, `server.address` resolution, and the `pseq`-gap loss
estimation all keep working, and now measure only the (local) UDP leg. In
shoveler mode there is no decoding, correlation, or document sink; the relay
is deliberately cheap. `--shovel` cannot be combined with `--tcp-port` (no
relay chaining), and options that only make sense with decoding active are
warned about and ignored, so one config file can serve a whole cluster.

While the central collector is unreachable, the shoveler spools framed
buffers to disk under `<cache-dir>/shovel/` (files named like the other
caches, with a `.frames` suffix) and replays them **oldest-first, ahead of
new traffic**, on reconnect — the same order-preserving choreography as the
HTTP sinks' caches. The spool is capped by `--spool-max` (default 1G; 0 =
unbounded), evicting the **oldest** buffers when full: during a long outage
fresh data is worth more than day-old data, and replay latency stays bounded.
Without `--cache-dir` the buffers are dropped and counted.

A frame has the source address of its datagram, so the central collector
knows the server as for a datagram which it receives itself. A server on the
host of the shoveler sends from a loopback address, which means nothing on
another host: the central collector would take it for a server on its own
host. So the shoveler puts its own address into the frame in place of a
loopback address, with the port of the datagram. It is the address from which
it connects to the central collector.

The wire protocol ("XSHV", version 1) is a simple length-prefixed framing;
all integers are network byte order, and any malformed field drops the
connection (the shoveler reconnects and replays from its spool). One hello,
then data frames:

| frame | offset | size | field |
| :-- | --: | --: | :-- |
| hello (once) | 0 | 4 | magic `"XSHV"` |
| | 4 | 1 | protocol version (1) |
| | 5 | 1 | flags (reserved, 0) |
| | 6 | 2 | auth token length T (max 4096) |
| | 8 | T | auth token bytes (may be empty) |
| hello reply | 0 | 1 | `0x01` accepted, `0x00` rejected (then close) |
| data (repeated) | 0 | 1 | frame type: `0x01` = data |
| | 1 | 1 | address family: 4 or 6 |
| | 2 | 2 | original UDP source port |
| | 4 | 4 or 16 | original source address |
| | — | 4 | payload length L (1 ≤ L ≤ 65536) |
| | — | L | one raw UDP monitoring datagram |

The hello carries an optional shared-secret token (`--shovel-token` on the
shoveler, `--tcp-token` on the collector; both accept `@<file>`), compared in
constant time. A rejected hello backs the shoveler off for 30s (it is a
configuration error, not a network blip; network failures retry after 5s).

One caveat: plain TCP has no application-level acknowledgement, so datagrams
already accepted by the kernel's socket buffer when the collector dies
abruptly are lost without being counted as drops (typically one flush window
per outage). The spool covers everything from the moment the failure is
detected.

## Quick start

```sh
# Collect to a file as NDJSON
xrdmoncollect -p 9930 -o /var/log/xrootd/fileops.ndjson -v

# Post directly to an OpenSearch data stream
xrdmoncollect -p 9930 --os-url https://opensearch:9200 \
              --os-index xrootd-file-ops --os-datastream \
              --os-user admin --os-pass secret

# Export to an OpenTelemetry collector / Grafana Alloy (logs, plus spans)
xrdmoncollect -p 9930 --otlp-url http://alloy:4318 --spans

# Forward NDJSON to a Logstash/Fluentd TCP input for buffering
xrdmoncollect -p 9930 --forward logstash.example.org:5044

# Shoveler on every cluster node: relay the local UDP stream over TCP
xrdmoncollect -p 9930 --shovel collector.example.org:9931 \
              --shovel-token @/etc/xrootd/shovel.token \
              --cache-dir /var/spool/xrootd/moncollect

# Central collector for the shovelers (TCP only; add -p to also take UDP)
xrdmoncollect --tcp-port 9931 --tcp-token @/etc/xrootd/shovel.token \
              --os-url https://opensearch:9200 --os-datastream
```

## Streams and documents

By default the `f` (file-stats) stream produces a per-close document on each
file close and maintains the `xrootd_collector_files_open{cluster,server}` gauge
(from the `isXfr` records and open/close records). A
file close is reported with `attributes["event.name"]` naming the direction:
`xrootd.read` when the close carried no write bytes, `xrootd.write` when it did.
That is the same distinction as `xrootd.operation.name`, which the document also
carries for consumers that key on attributes only.

XRootD serves both whole-file copies and partial or random data access, and the
close says which without the collector having to decide: `file.size` (the size
captured at open) sits next to `xrootd.read_bytes`, `xrootd.readv_bytes` and
`xrootd.write_bytes`, so a consumer applies whatever coverage rule it means —

```
read_bytes + readv_bytes >= file.size      # the whole file was read
```

— rather than inheriting one baked in here. `xrootd.open_seen` says whether the
open was joined at all, which is what decides whether `file.size` is available,
and `xrootd.forced_close` says whether the client concluded the operation or was
disconnected mid-way. Operations are counted in
`xrootd_collector_io_total{cluster,server,op}` and the bytes they moved in
`xrootd_collector_io_bytes_total{cluster,server,op}`.

### Streams

Several opt-in streams add finer-grained events:

- `--sessions` enables per-session activity correlation: every file close that
  named the user is folded into a per-session rollup, and a `session` document
  (`attributes["event.name"]` = `xrootd.session`) is emitted on each client
  disconnect (`isDisc`). An `isDisc` record with user dictid 0 ends no session
  and is only counted: the server sends one for each bound stream (`kXR_bind`)
  and for each connection without a `u` record, thus for all connections when
  `xrootd.monitor` does not have `user`. The session `attributes` carry running totals
  (`xrootd.session.files`, `.reads`, `.writes`, `.read_bytes`, `.readv_bytes`,
  `.write_bytes`, `.errors`, `.start_time`/`.end_time`/`.duration` — see
  [Session times](#session-times) below; `read_bytes` and `readv_bytes` are kept
  apart so vectored access stays distinguishable from sequential) and a capped
  `xrootd.session.recent_files` list (the most recent closed files, each with
  `file.path`, `xrootd.operation.name`, `xrootd.bytes`). The
  totals cover every closed file; only the `recent_files` list is bounded, so a
  long session (a batch job opening many files in a dataset) stays
  memory-bounded. A client that hits an error and disconnects therefore yields
  one document with as much of its activity as the server reported. **Off by
  default** — when disabled no rollup is accumulated and no `session` document is
  produced, saving the per-session memory and receive-thread work for
  deployments that only consume the per-file documents.

  <a id="session-times"></a>
  **Session times.** `xrootd.session.start_time`, `.end_time` and `.duration`
  are **always present** on a session document, and the duration is never
  negative. The window also **encloses every record the session accounts for**:
  no open, I/O trace, close, error or redirect belonging to it falls outside,
  and with `--spans` no child span escapes the session span that parents it.

  That guarantee is not free, because no record carries an exact time. A
  record's time is interpolated across the window of the packet carrying it, so
  two records from different packets — and especially from different streams,
  which window independently — carry independent estimation error. An operation
  that really did finish before the client disconnected can arrive stamped
  after it. The collector therefore tracks the earliest and latest time of any
  record naming a session and widens the resolved window to cover both.

  The start has a second problem on top: the wire carries no time at all on a
  map record, so the login can only be timed by the collector, whose
  clock is not the reporting server's. The collector estimates the offset
  between the two per server incarnation (from the window ends the `f` stream
  already carries) and resolves the start from the evidence available,
  reporting which in `xrootd.session.start_time_source`:

  | `start_time_source` | Derived from | Accuracy |
  | :-- | :-- | :-- |
  | `login` | the `t`-stream disconnect's connect duration, subtracted from its time | exact to the second the server reported it in |
  | `connect` | the `u` login record's arrival, translated into the server's clock | true login, within the receive batching interval |
  | `first_activity` | the earliest record naming the session (open, I/O trace, isXfr record, error, close, redirect) | exact, but misses the login and authentication — unless it simply predates the other candidates |
  | `disconnect` | the disconnect itself | none: the session is reported as an instant |

  The **earliest admissible** candidate wins, ties going to the more
  authoritative one; `first_activity` therefore also covers the case where
  observed activity predates a login estimate that came out too late. Candidates
  are admitted only within the session's own
  `[incarnation start, disconnect or last activity]` range, so a badly skewed
  clock degrades the start to a later rung rather than producing a wrong or
  missing one. The companion counter
  `xrootd_collector_session_starts_total{cluster,server,source}`
  makes the mix visible: a server reporting mostly `disconnect` is losing `u`
  records, or its `xrootd.monitor` destination lacks the `user` flag.

  When the isDisc record itself carries no usable time (its packet's TOD
  was lost) and no close was folded, the end must be *estimated* through that
  same clock offset — and the end doubles as the session document's record
  timestamp. Since the offset is a running maximum over server-reported window
  ends, one bogus window time poisons it for the rest of the hour. An estimate
  landing more than five minutes ahead of the collector's clock therefore falls
  back to the collector's own time, because a strict OTLP receiver (Loki, for
  one) refuses far-future timestamps outright and the refused document would be
  quarantined and lost. Server-*stamped* times are reported as-is, like every
  other document's.
- `--spans` additionally emits an OpenTelemetry **span** document alongside each
  concluded-operation log: a file-operation span per close or failed operation
  (spanning open → close, with `status` `STATUS_CODE_OK`/`STATUS_CODE_ERROR`) and,
  with `--sessions`, a session span (the trace root) per disconnect. Every log
  already carries a deterministic `traceId`/`spanId` (the trace keyed by the
  client session `src|stod|user`, the span by the file id), so the span document
  simply re-frames the same identity with the OTLP span fields (`name`, `kind`,
  `startTimeUnixNano`/`endTimeUnixNano`, `status`, `parentSpanId`) for a tracing
  backend. The same session identity is also emitted as the semconv
  `session.id` attribute, so log stores without a tracing UI (Loki structured
  metadata, OpenSearch) can group a session's documents directly.
  **Off by default**; like the logs it can be high volume. **Spans are what
  create traces**: without `--spans` nothing is written to `/v1/traces`, so a
  logs-only export — however many `traceId`s the logs carry — shows no traces in
  Tempo/Grafana (logs correlate *to* traces, they do not create them).

  <a id="span-nesting"></a>
  **Span nesting.** The waterfall is **session → file → I/O**, and a child span
  is always inside its parent in time. That has to be arranged, because no
  record carries an exact time: each is interpolated across the window of the
  packet carrying it, and the three streams window independently. The `t`
  stream is by far the coarsest — records between two window timing marks are spread
  across the window, and those after the last mark all land on its start, there
  being nothing yet to bound them above. Measured against a real server, a raw
  I/O record misses its file's span by tens of seconds in either direction,
  against file spans a fraction of a second long. So:

  * an I/O record is clamped into the interval its file is known to have been
    open — it cannot precede the open, and it cannot follow the moment the
    collector received the packet reporting it. Both bounds are physical;
    neither invents precision the stream did not have;
  * whatever survives that and still outruns the close widens the file's span,
    which is the only direction left once the record has been emitted. It does
    **not** widen `xrootd.operation.duration`, which stays the open → close
    estimate rather than absorbing another stream's windowing error;
  * the session's window in turn encloses every record it accounts for (see
    [Session times](#session-times)).

  **Known gap.** The `f` and `t` streams flush on their own schedules, so an
  I/O record routinely arrives *before* the `f`-stream `open` of the file it is
  on. It cannot be correlated at that point, so its `traceId` falls back to the
  session-less key while its `parentSpanId` still names the file's span — a
  span in one trace claiming a parent in another, which a tracing backend draws
  as a broken root rather than as I/O detail. Those records are also the ones
  the clamp above cannot bound below. Withholding them is not an option — on a
  busy server they are the majority, so a collector that dropped them would
  emit almost no I/O spans at all. Closing this properly means correlating the
  file earlier than the `f`-stream open, which is a change to the correlation
  model rather than to the span arithmetic.
- `--traces` turns each `t` (I/O trace) record into a document
  (`attributes["event.name"]` = `xrootd.io.read`/`xrootd.io.write` with
  `xrootd.io.offset`, `xrootd.io.length` and the resolved `file.path`, plus
  `xrootd.io.readv`, `xrootd.io.open`, `xrootd.io.close`,
  `xrootd.io.disconnect`, and `xrootd.io.appid`; the `xrootd.io.` prefix keeps
  the detail stream apart from the per-file documents). This
  is **high volume** (one record per I/O) — enable only when the detail is
  needed. Requires `io` in the server's monitor `dest` list and the path
  dictionary (`d` stream) to resolve file names. Every record carries the client
  session `traceId`. A true I/O op (`read`/`write`/`readv`) gets its **own**
  `spanId` and, with `--spans`, a companion child span parented on the file's
  span — so the trace waterfall reads **session → file → I/O**. File
  markers (`open`/`close`) instead carry the file's `spanId` (they are
  already represented by that span), and a `disconnect` the session span. The one
  exception is `appid`, which carries no dictionary id and so cannot be
  correlated. The opening user is resolved from the file id, so the file's
  `open` (`f` stream) must have been seen — otherwise the record falls back to
  the session-less trace, exactly as a close without a joined open does (this
  is common, and its consequences for the waterfall are covered under
  [Span nesting](#span-nesting)).
- `--gstream` forwards each `g` (plugin) record — from the `oss`, `pfc`,
  `throttle`, `tpc`, `http` g-streams — as a document tagged with its provider,
  embedding the plugin's JSON payload. Requires `xrootd.mongstream` on the
  server. Independently of document emission, when `--metrics-port` is set the
  `oss`, `pfc`, `tpc`, `throttle` and `http` providers are also parsed into
  aggregate metrics (see below); the cumulative providers (`oss`, `throttle`
  `io_total`, `http` counts) are converted to counter deltas. `ccm` and
  `tcpmon` are forwarded only.
- The `x` (FRM stage/migrate) and `p` (FRM purge) records are always decoded
  into an `frm` document (`attributes["event.name"]` = `xrootd.frm`;
  `xrootd.operation.name`, `user.name`, `file.path`, and — for purge — `file.size`)
  and counted in `xrootd_collector_frm_events_total{cluster,server,op}` /
  `xrootd_collector_frm_purge_bytes_total`. Emitted by a File Residency
  Manager.
- `--redirects` turns each `r` (redirect) record into a concluded-operation
  document: an `attributes["event.name"]` = `xrootd.redirect` report with
  `xrootd.operation.state` `"Redirected"`, the triggering
  `xrootd.operation.name`, the destination
  (`xrootd.redirect.kind`, `xrootd.redirect.target.address`,
  `xrootd.redirect.target.port`), the redirected `file.path`, and the joined
  user/client attributes. A redirect concludes the operation from the
  redirector's point of view (the data server that ultimately serves the file
  emits its own `Successful`/`Failed` close). Emitted mainly by
  redirectors/managers; requires `redir` in the monitor `dest` list. Redirects
  are also counted in `xrootd_collector_redirects_total{cluster,server,kind}`
  regardless of this flag.

The `u` (user), `d` (path) and `i` (appinfo) dictionaries are always consumed:
they resolve identities and paths for the other streams, and the appinfo (`i`)
is joined to each file operation document by session descriptor (adds `xrootd.app`
when the client set one and it differs from the login `&y=`, which is
`user_agent.original`).

The `=` (server identity), `T` (token) and `U` (user experiment/activity)
records are also always consumed:

- `=` (`MAPIDNT`) yields a one-off `server_ident` document
  (`attributes["event.name"]` = `xrootd.server_ident`) per server incarnation
  (its `resource`: `service.namespace`, `service.name`,
  `service.instance.id`, `service.version`, `server.address`, `server.port`,
  `process.executable.name`) and that identity is joined into every file operation
  document's `resource`. Re-sent identically each `ident` interval; the
  collector emits the document only when it changes.
- `T` (`MAPTOKN`) carries the token identity (subject, VO, role, groups). Keyed
  by the user dictid in its `&Uc=` field (the record has a dictid of its own,
  which no other record uses), it joins onto each document as `user.id`, `xrootd.vo`,
  `user.roles` and `xrootd.groups`. There is no VO metric: the VO is not reliable
  enough across the monitoring stream to aggregate on. `xrootd.vo` comes from the
  token when present, else from the auth CGI `&o=` — but only for methods that
  can actually convey a VO (gsi with VOMS, sss, ztn, http/https); a `&o=` from
  unix/krb5/pwd/host auth is ignored rather than surfacing fake VO values.
  (For SciTokens the `T` record's own `&o=` is the token *issuer*.)
- `U` (`MAPUEAC`) carries the SciTags packet-marking flow labels (experiment
  and activity ids), joined onto file operations as
  `scitags.experiment_id`/`scitags.activity_id`.
  With `--scitags <src>` pointing at a SciTags registry (the scitags.org schema:
  a top-level `"experiments"` array of `{expId, expName, activities:[{activityId,
  activityName}]}`), those numeric ids are additionally mapped to human names —
  `scitags.experiment` and `scitags.activity`. These stand on their own (group
  by them in dashboards); they are deliberately not folded into `xrootd.vo`,
  which carries only genuine VO information. The numeric ids are always
  emitted, so the field is present with or without the registry; a
  missing/unparseable source is warned about at start-up and otherwise ignored.

  `<src>` is either a local file path or an `http(s)://` URL (e.g. the official
  `https://www.scitags.org/api.json`). A URL source is re-fetched in the
  background every `--scitags-refresh` seconds (default 3600; `0` disables) so a
  long-running collector tracks changes in the published registry; the swap is
  atomic with respect to the decode loop, and a failed re-fetch keeps the current
  registry. A URL source requires that the collector was built with libcurl.

### Dataset capture (`--dataset`)

Every document that carries a `file.path` also carries the OTel-semconv
`file.name`, `file.directory` (the path's directory, no trailing slash), and
`file.extension` (the last extension without the leading dot — `gz` for
`.tar.gz`; omitted for dotfiles and extension-less names). For dataset-level
popularity (see [Data popularity dashboards](#data-popularity-dashboards)),
`--dataset <re>` additionally emits `xrootd.dataset`: `<re>` is a POSIX
extended regular expression matched against each file path, and its first
capture group becomes the attribute value. For a CMS-style namespace
(`/store/<class>/<era>/<primary-dataset>/…`):

```sh
xrdmoncollect ... --dataset '^/store/[^/]+/[^/]+/([^/]+)/'
```

Pick the group per namespace (an EOS instance might capture the project
directory, ATLAS the dataset container). The pattern is compiled once at
start-up (an uncompilable one is rejected) and matched once per *emitted*
document on the serializer thread — never in the UDP receive path — so the
cost is negligible at realistic close rates; keep it anchored and simple. A
path the pattern does not match simply gets no `xrootd.dataset`.

### Document filtering (`[filter "…"]`)

A site's monitoring stream usually carries a good deal of activity that is
essential to its administrators but noise to everyone else: on an EOS instance,
FST-to-FST replication, draining, balancing and the namespace's own accesses.
Filter rules let the collector drop that traffic, or merely tag it so a
dashboard can exclude it while the records stay available.

Rules live in the collector's configuration file, one `[filter "<name>"]`
section per rule. There is no command-line equivalent:

```ini
[xrdmoncollect]
port = 9930

# Tag this instance's internal traffic, but keep it.
[filter "eos-internal"]
user     = daemon, root, ~^[0-9]+$
authprot = sss
action   = tag
label    = internal

# Drop the namespace's own bookkeeping accesses outright.
[filter "eos-proc"]
path   = /eos/*/proc/*
action = drop

# ... but never drop anything belonging to a real VO user.
[filter "keep-vo"]
vo     = ~.+
action = keep
```

> **Keys must start in column 1.** The INI parser treats an indented line as a
> continuation of the preceding key's value, so indenting a rule's keys folds
> everything after the first one into that first key. The collector rejects the
> recognisable cases at start-up rather than loading a rule that matches
> nothing, but the safe habit is simply not to indent.

**Reserved keys.** `action` is `tag` (the default), `drop` or `keep`; `label` is
the tag applied by a matching rule, defaulting to the rule's own name. Every
other key is a match condition, and an unrecognised one is a start-up error —
a rule that silently matches nothing is indistinguishable from one that works
until documents start going missing.

**Matching.** Conditions within a rule are ANDed. A value is a comma-separated
OR-list (a repeated key works too, and is equivalent), and each alternative is

* an **exact** string by default, so `daemon` never matches `mydaemon`;
* a **glob** when it contains `*` or `?` — `fnmatch(3)` with no flags, so `*`
  crosses `/` and `path = /eos/*/proc/*` reads as written;
* a **POSIX extended regular expression** when it starts with `~`, compiled
  once at start-up (an uncompilable one is rejected there) and matched
  unanchored, so anchor it yourself: `~^[0-9]+$` for a bare numeric uid.

A leading `!` on the whole value negates the condition.

A condition whose field the document does not carry **never matches, negated or
not**. That is what keeps `user = daemon` from firing on a server identification
document, which has no user at all — so read `user = !daemon` as "has a user
and it is not daemon", not "has no daemon user". Both polarities failing open
is the safe default for a drop rule.

**Resolution is independent of rule order.** Every rule is evaluated; each
matching rule contributes its label to `xrootd.filter.labels` (a sorted,
de-duplicated string array under `attributes`); and the document is dropped only
when some matching rule says `drop` and none says `keep`. So `keep` beats
`drop` beats `tag`, however the rules happen to be written. A dropped document
is still labelled internally, so a `keep`-rescued one records why it matched.

**Condition keys.** Short names for the fields worth filtering on; anything else
in the document is reachable as a raw `attributes.<key>` or `resource.<key>`
path (for example `attributes.xrootd.session.files`).

| key | document field | key | document field |
|---|---|---|---|
| `user` | `user.name` | `path` | `file.path` |
| `userid` | `user.id` | `dir` | `file.directory` |
| `role` | `user.roles` *(array)* | `filename` | `file.name` |
| `vo` | `xrootd.vo` | `ext` | `file.extension` |
| `groups` | `xrootd.groups` | `dataset` | `xrootd.dataset` |
| `authprot` | `xrootd.auth.method` | `event` | `event.name` |
| `proto` | `network.protocol.name` | `op` | `xrootd.operation.name` |
| `scheme` | `url.scheme` | `state` | `xrootd.operation.state` |
| `client` | `client.address` | `error` | `error.type` |
| `clientip` | `network.peer.address` | `provider` | `xrootd.gstream.provider` |
| `clientsite` | `xrootd.client.site` | `target` | `xrootd.redirect.target.address` |
| `app` | `user_agent.name` | `session` | `session.id` |
| `appver` | `user_agent.version` | `severity` | `severityText` *(top level)* |
| `appinfo` | `user_agent.original` | `server` | `server.address` *(resource)* |
| `appid` | `xrootd.app` | `cluster` | `service.namespace` *(resource)* |
| `experiment` | `scitags.experiment` | `service` | `service.name` *(resource)* |
| `activity` | `scitags.activity` | `program` | `process.executable.name` *(resource)* |
| | | `version` | `service.version` *(resource)* |
| | | `site` | `xrootd.site` *(resource)* |

An array field (`role`) matches when any element does; numbers and booleans are
matched as their printed form (`attributes.xrootd.error.code = 3011`,
`attributes.xrootd.open_seen = true`); objects never match.

**What filtering does not touch.** Rules run on the finished document,
immediately before it reaches the sinks, and after everything else in the
pipeline. So a dropped document is still fully accounted for in the Prometheus
series ([Aggregated metrics](#aggregated-metrics-prometheus)) and still folded
into its session rollup — the
aggregate view of the cluster stays complete while the document stream is
cleaned up. `filtered_documents_total` counts what was suppressed, and the
`-v` exit summary reports it as `filtered=`. Filtering also does not reduce
the collector's memory use: the correlation state is built either way, so
`--max-memory` should be sized as if no filter were configured.

A few consequences worth knowing:

* Rules apply to **all sinks at once** — the file/`--bulk` output, OpenSearch,
  OTLP and `--forward`. There is no per-sink filtering.
* A dropped log document takes its companion `--spans` span with it, and a
  tagged one passes the label on to its span, so a trace is never left with a
  parentless child.
* Identity attributes (`user`, `vo`, `authprot`, `client`, …) are attached to
  the file operation, error, redirect and session documents, but **not** to the
  per-I/O `--traces` records or to `xrootd.gstream` documents, which carry no
  identity. With `--traces` enabled, suppressing a session's I/O records needs a
  second rule keyed on something they do carry, such as `path`/`dir` or
  `event = ~^xrootd\.(read|write|readv)$`.
* Filtering on session-level identity keeps a whole trace together, since the
  same identity is present on the session document and on each of its file
  operations. A rule that matches only some of them will leave a partial trace.
* `--debug` raw record dumps bypass the filter entirely; they are a decoder
  dump, not a document stream.

At start-up the collector reports the rules it loaded, whether or not `-v` was
given:

```
xrdmoncollect: 3 filter rule(s) loaded (1 tag, 1 drop, 1 keep)
```

### Output document

The per-operation document uses the OpenTelemetry-aligned schema described under
[Serialization](#serialization): a process-level `resource` object and an
event-level `attributes` object. One object per file close. The example below
shows a fully-populated successful read (server configured with
`lfn ops ssq xfr auth`, token and SciTags records present, `--dataset` and
`--scitags` set):

```json
{
  "resource": {
    "service.namespace": "eosatlas",
    "service.name": "fst",
    "service.instance.id": "srv1.example.org:1094",
    "service.version": "5.6.1",
    "server.address": "srv1.example.org",
    "server.port": 1094,
    "process.executable.name": "xrootd",
    "xrootd.site": "CERN-PROD",
    "xrootd.server.id": 42,
    "xrootd.server.incarnation": 1700000000
  },
  "scope": { "name": "xrdmoncollect", "version": "v6.1.0" },
  "@timestamp": "2026-07-02T10:00:32.000Z",
  "timeUnixNano": "1751450432000000000",
  "observedTimeUnixNano": "1751450432100000000",
  "severityNumber": 9, "severityText": "INFO",
  "traceId": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
  "spanId": "3ab4c1d2e3f40516",
  "eventName": "xrootd.read",
  "attributes": {
    "event.name": "xrootd.read",
    "file.path": "/store/data/Run2026A-PromptReco/file.root",
    "file.name": "file.root",
    "file.directory": "/store/data/Run2026A-PromptReco",
    "file.extension": "root",
    "file.size": 1073741824,
    "xrootd.dataset": "Run2026A-PromptReco",
    "xrootd.file.read_write": false,
    "client.address": "wn.example.org",
    "network.peer.address": "192.0.2.17",
    "network.type": "ipv4",
    "network.transport": "tcp",
    "network.protocol.name": "xroot",
    "session.id": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
    "user.name": "alice",
    "user.id": "https://issuer/sub42",
    "user.roles": ["production"],
    "xrootd.vo": "atlas", "xrootd.groups": "/atlas/prod",
    "xrootd.auth.method": "gsi",
    "user_agent.name": "xrdcp", "user_agent.version": "v5.6.1",
    "user_agent.original": "task=prod-copy",
    "xrootd.client.site": "client-site",
    "xrootd.app": "job=1234",
    "scitags.experiment_id": 8, "scitags.experiment": "cms",
    "scitags.activity_id": 3, "scitags.activity": "analysis",
    "xrootd.operation.name": "read",
    "xrootd.operation.state": "Successful",
    "xrootd.open_seen": true,
    "xrootd.forced_close": false,
    "xrootd.operation.start_time": "2026-07-02T09:55:32.000Z",
    "xrootd.operation.duration": 300.25,
    "xrootd.read_bytes": 805306368,
    "xrootd.readv_bytes": 268435456,
    "xrootd.write_bytes": 0,
    "xrootd.read_ops": 320,
    "xrootd.readv_ops": 16,
    "xrootd.write_ops": 0,
    "xrootd.readv_segs": 4096,
    "xrootd.read_min": 4096,
    "xrootd.read_max": 8388608,
    "xrootd.readv_min": 1024,
    "xrootd.readv_max": 4194304,
    "xrootd.readv_segs_min": 4,
    "xrootd.readv_segs_max": 512,
    "xrootd.write_min": 0,
    "xrootd.write_max": 0,
    "xrootd.read_sumsq": 8.1e18,
    "xrootd.readv_sumsq": 2.9e17,
    "xrootd.rsegs_sumsq": 1.2e9,
    "xrootd.write_sumsq": 0.0,
    "xrootd.is_local": true
  }
}
```

A few document fields cannot appear in this (successful, xroot)
example because they are situational: a failed operation replaces
`"Successful"` with `"Failed"` and adds `error.type` (the name of the kXR
error code) and `xrootd.error.code`; a session over the HTTP bridge carries
`url.scheme` (`http`/`https`, with `network.protocol.name` `"http"`); a
redirect report (`--redirects`) carries `xrootd.operation.state`
`"Redirected"` plus `xrootd.redirect.kind` and
`xrootd.redirect.target.{address,port}`. The `*_sumsq` fields appear only with
`ssq` in the server config.

The request-size extremes (`*_min`/`*_max`, and `readv_segs_min`/`_max` for the
segment count per `readv()`) arrive with the `ops` block, and their presence
carries information:

- **`0`/`0`** — the operation never ran. The server zeroes the pair in that
  case, so a pure read reports `write_min`/`write_max` as `0`.
- **absent** — the operation ran but the extremes were not measured. XRootD
  maintains them only for a file tracked at `XrdXrootdFileStats::monOps` or
  above; at the lower level the op *counts* are real while the extremes keep
  their unset sentinel. Reporting that sentinel would look like a 2 GiB minimum
  request, so the collector omits the pair instead. A close can therefore carry
  `xrootd.read_ops` with no `xrootd.read_min`.

Failures come in two shapes (both logged at `severityText` `ERROR`,
`severityNumber` 17; see [WLCG field mapping](#wlcg-field-mapping) for the
semantics). A **failed open** never produced a close, so the server reports it
as a dedicated terminal record: the document carries the identity and `file.*`
attributes but no byte totals, and the failed operation *is* the event name and
the operation name. Abbreviated to the fields that differ from the
successful example (`resource` and the remaining identity attributes are as
above):

```json
{
  "resource": { "service.name": "xrootd", "server.address": "srv1.example.org" },
  "scope": { "name": "xrdmoncollect", "version": "v6.1.0" },
  "@timestamp": "2026-07-02T10:02:07.000Z",
  "timeUnixNano": "1751450527000000000",
  "observedTimeUnixNano": "1751450527100000000",
  "severityNumber": 17, "severityText": "ERROR",
  "traceId": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
  "spanId": "5c6d7e8f90a1b2c3",
  "eventName": "xrootd.open",
  "attributes": {
    "event.name": "xrootd.open",
    "file.path": "/store/data/missing.root",
    "file.name": "missing.root",
    "file.directory": "/store/data",
    "file.extension": "root",
    "client.address": "wn.example.org",
    "session.id": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
    "user.name": "alice",
    "xrootd.operation.name": "open",
    "xrootd.operation.state": "Failed",
    "xrootd.error.code": 3011,
    "error.type": "File or object not found"
  }
}
```

A **failed operation** (a terminal read/write error recorded during the
session, or a failed close) is reported on the close record itself, so the
document keeps the full close shape — partial byte totals, `ops`/`ssq`
detail, `open_seen`, the byte-derived `read`/`write` direction — and adds
the error fields (the error-category byte, `read` here, feeds the
`errors_total{error_type}` metric label instead):

```json
{
  "resource": { "service.name": "xrootd", "server.address": "srv1.example.org" },
  "scope": { "name": "xrdmoncollect", "version": "v6.1.0" },
  "@timestamp": "2026-07-02T10:03:12.000Z",
  "timeUnixNano": "1751450592000000000",
  "observedTimeUnixNano": "1751450592100000000",
  "severityNumber": 17, "severityText": "ERROR",
  "traceId": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
  "spanId": "7a8b9c0d1e2f3041",
  "eventName": "xrootd.read",
  "attributes": {
    "event.name": "xrootd.read",
    "file.path": "/store/data/Run2026A-PromptReco/file.root",
    "file.name": "file.root",
    "file.directory": "/store/data/Run2026A-PromptReco",
    "file.extension": "root",
    "file.size": 1073741824,
    "client.address": "wn.example.org",
    "session.id": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
    "user.name": "alice",
    "xrootd.operation.name": "read",
    "xrootd.operation.state": "Failed",
    "xrootd.error.code": 3005,
    "error.type": "Filesystem error",
    "xrootd.open_seen": true,
    "xrootd.forced_close": false,
    "xrootd.operation.start_time": "2026-07-02T10:02:52.000Z",
    "xrootd.operation.duration": 20.5,
    "xrootd.read_bytes": 4096,
    "xrootd.readv_bytes": 0,
    "xrootd.write_bytes": 0
  }
}
```

Note that the failure does not change the event name: the close still reports
the direction it had, with `xrootd.operation.state` carrying the outcome. The
byte totals are what the operation managed before it aborted — 4 KiB of a 1 GiB
file here — so a consumer comparing them against `file.size` sees the shortfall
directly.

`xrootd.open_seen` is `false` (and the `file.*`, `user.*`, `client.*`
attributes are absent) for a close whose open record was lost or predates the
collector — the byte totals are still reported. Empty/zero
fields are omitted, so a given document only carries what the server actually
reported.

And a `session` document (`--sessions`), emitted when the client disconnects,
rolling up everything it did — the root of its trace:

```json
{
  "@timestamp": "2026-07-02T10:14:07.000Z",
  "eventName": "xrootd.session",
  "severityText": "INFO",
  "traceId": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
  "spanId": "3c1a8b0d4e2a6f37",
  "resource": {
    "service.name": "xrootd",
    "server.address": "eos-node-12.example.org"
  },
  "attributes": {
    "event.name": "xrootd.session",
    "session.id": "9f1c8b0d4e2a6f37c1a8b0d4e2a6f371",
    "user.name": "alice",
    "client.address": "wn.example.org",
    "xrootd.vo": "cms",
    "xrootd.session.start_time": "2026-07-02T09:55:30.000Z",
    "xrootd.session.end_time": "2026-07-02T10:14:07.000Z",
    "xrootd.session.duration": 1117.0,
    "xrootd.session.start_time_source": "login",
    "xrootd.session.files": 2,
    "xrootd.session.reads": 2,
    "xrootd.session.writes": 0,
    "xrootd.session.read_bytes": 805310464,
    "xrootd.session.readv_bytes": 268435456,
    "xrootd.session.recent_files": [
      { "file.path": "/store/data/Run2026A-PromptReco/file.root",
        "xrootd.operation.name": "read",
        "xrootd.bytes": 1073741824 },
      { "file.path": "/store/data/Run2026A-PromptReco/other.root",
        "xrootd.operation.name": "read",
        "xrootd.bytes": 4096 }
    ]
  }
}
```

The three time fields and `start_time_source` are always present, and the window
encloses every record the session accounts for (see
[Session times](#session-times)); the counters are always present but the byte
totals, like everywhere else, are omitted when zero.

### WLCG field mapping

The schema covers the WLCG transfer-monitoring fields that XRootD currently puts
on the wire. Mapping (and the server config each needs):

| WLCG field | XRootD field | Source / requires |
| :-- | :-- | :-- |
| file_name | `file.path` (+ `file.name`/`file.directory`/`file.extension`) | `fstat … lfn` |
| dataset | `xrootd.dataset` | `--dataset <regex>` capture on `file.path` |
| operation_type | `xrootd.operation.name` (`read`/`write`) | `fstat … xfr` |
| operation_state | `xrootd.operation.state` (`Successful`/`Failed`/`Redirected`) | `fstat` (terminal report); `Redirected` from `r` with `--redirects` |
| error_message | `error.type` (name of the kXR error code) | `fstat … err` (failed open / I/O / close) |
| error_category | `xrootd.operation.name` + `xrootd.error.code` | `fstat … err` (failed open / I/O / close) |
| server_name/site | `server.address` / `service.namespace` | `=` ident (`all.sitename`/`XRDSITE` for the cluster) |
| server_ip / hostname | `server.address` | `=` ident, else UDP source (loopback → public address / local FQDN) |
| client_ip / hostname | `client.address` (name first, from `@host` or `&h=`) / `network.peer.address` (IP) | `u` descriptor / auth `&h=` (server DNS config) / login CGI `&a=` (numeric IP, 6.x+) |
| client_app / version | `user_agent.name` (`&x=` executable, else `xrootd`) / `user_agent.version` / `user_agent.original` (`&y=`) | login appinfo (`&x=`/`&R=`/`&y=`) |
| ip_version | `network.type` (`ipv4`/`ipv6`) | login appinfo (`&I=`) |
| client_site | `xrootd.client.site` | login appinfo (`&S=`, client `XRDSITE`/`XRD_SITE`) |
| auth_method | `xrootd.auth.method` | **`… auth`** |
| user | `user.name` (token `&n=` preferred over descriptor) / `user.id` (token `&s=`, else login DN `&n=`) | `u` / `T` token |
| vo | `xrootd.vo` | `T` token, else `… auth` (`&o=` from a VO-bearing method: gsi/sss/ztn/http(s)) |
| activity | `scitags.experiment`/`scitags.activity` (names), `scitags.*_id` (numeric), `user.roles` | `U` SciTags + `--scitags` registry; `T` token for role |
| start_time / end_time | `xrootd.operation.start_time` / the record's `@timestamp` | f-stream `FileTOD` window, interpolated per record |
| bytes | `xrootd.{read,readv,write}_bytes` | `fstat … xfr` |
| is_local (LAN/WAN) | `xrootd.is_local` | derived: client vs server domain (needs `=` ident) |

`client.address` carries the client's resolved name when one is known, with
the IP address only as a fallback (per the OTel semantic conventions). The
name is taken from the first real hostname among the `u` descriptor's `@host`
and the auth-reported `&h=` — both reverse-resolved by the *server* at login
time depending on its DNS configuration; the collector itself never does DNS
in the receive path. When the name wins, the numeric client IP the
server puts in the login CGI (`&a=`, XRootD 6.x+) is kept as
`network.peer.address` (the direct peer). When no name is available,
`client.address` is that numeric IP (or the descriptor's IP literal against
an older server). The client's port is never reported: it is not on the
monitoring wire (the `&a=` CGI strips it by construction, and the
descriptor's `:<n>` field is a server-side file descriptor, not a port).

The client's access protocol (the descriptor's `<prot>` field) travels as
`network.protocol.name` (`xroot`, `http`); a session that came in over the
HTTP bridge additionally carries `url.scheme` (`http`/`https`). Per-request
HTTP detail (method, status code) is not on the monitoring wire — the `http`
g-stream reports only cumulative per-method/status counters, which feed the
aggregated `xrootd_collector_http_requests_total` metric.

`server.address` is the single canonical server-name field. Its precedence
is: the host advertised on the `=` ident stream (when it is a real name, not
an IP literal; a `localhost*` name is replaced by the collector's own FQDN),
else — for a server reporting from the loopback address (the common
co-located collector + server setup, where the UDP source is
`::1`/`127.0.0.1`) — the collector's own local FQDN, since the reporting
server runs on the same host, else the numeric source IP.

Loopback literals (`127.0.0.0/8`, `::1`) that would otherwise be emitted in
`client.address`/`server.address` are replaced with this host's public
address: at startup (never in the receive loop) the collector resolves its own
FQDN once and caches the first non-loopback IPv4 and IPv6 address; when name
resolution yields nothing usable (e.g. `/etc/hosts` pinning the host name to
`127.0.1.1`), the first public — else private — interface address of each
family is used instead. A loopback of one family is replaced by the cached
address of the same family, falling back to the other family, then to the
FQDN. `--no-resolve` disables all of these substitutions (leaving the numeric
addresses and names as received). A *remote* server is never reverse-resolved
here — that hostname comes from its `=` ident, and a blocking reverse-DNS
lookup of an arbitrary source IP would stall the UDP receive loop.

`xrootd.is_local` is a heuristic: it is `true` when the client
(`client.address`, which is name-first) and the reporting
server share a registered domain (the part after the first host label),
`false` when they differ, and **omitted** when either side is an IP literal or
the server host is unknown (no `=` ident yet). It has no metric of its own —
derive the split from the documents.

`xrootd.operation.state` is the authoritative success/failure of the
operation: a plain close reports `Successful`, while a failed open, a
mid-operation read/write error, or a failed close reports `Failed` together
with `xrootd.operation.name` (the operation that failed:
`open`/`read`/`write`/`close`; named after semconv's `nfs.operation.name`),
`xrootd.error.code` (the kXR error code), and `error.type` (the name of that
code, for example `File or object not found`). The server sends no error
text, so `error.type` has a low cardinality. On a failed *close* the record
keeps its byte-derived `read`/`write` operation name — the error-category
byte still drives the `xrootd_collector_errors_total{cluster,server,error_type}`
metric label.

The server reports errors only with the `err` option of `xrootd.monitor
fstat`. A failed open then gives an `isError` f-stream record, and a file
that had an error gets a close record with `hasERR` and the **first** error of
the file: a failed `read`/`readv`/`pgread`/`write`/`writev`/`pgwrite`,
`sync`/`truncate`, or a failed close. Errors that the client request causes,
for example a readv past EOF or an invalid pgwrite, are not reported. The
`isError` record covers open failures reported synchronously (`fsError`),
asynchronously (the deferred-open callback, when the file system gives the
path to it), and the early `do_Open` denials that bypass `fsError` — notably a
second writer rejected with `kXR_FileLocked`. Its `fileID` is zero: the record
has no dictid for the path, and it always carries the inline lfn, also without
the `lfn` option. A disconnect-driven
(`xrootd.forced_close`) close is **not** a failure unless an error was
actually recorded.

A third terminal state, `"Redirected"`, is reported for `r`-stream redirect
records (with `--redirects`): from the redirector's point of view the operation
concluded by sending the client elsewhere. The redirect destination travels as
`xrootd.redirect.kind`, `xrootd.redirect.target.address`, and
`xrootd.redirect.target.port`; the data server that ultimately serves the file
emits its own `Successful`/`Failed` close.

`xrootd.client.site` is the site the *client* advertises for itself: an XRootD
client that has `XRDSITE` (or `XRD_SITE`, which takes precedence) set in its
environment sends it in the login CGI (`xrd.site`), the server folds it into the
user-map appinfo (`&S=`), and the collector surfaces it as `xrootd.client.site`.
It is absent when the client does not advertise one. (This is distinct from
`service.namespace`, which is the *reporting server's* storage cluster —
`all.sitename` in its config, exported as `XRDSITE` — from the `=` ident
record. A name that is only dots — `XrdOucSiteName`'s sanitization of an
entirely invalid name, e.g. a stray `XRDSITE` env var inherited by a daemon
with no `all.sitename` directive — is dropped as carrying no information.)

### Monitoring stream field mapping

These tables give the concrete wire-field → JSON-key mapping for every XRootD
monitoring stream. Both sinks serialize the **same** canonical document (see
[Sink comparison](#sink-comparison-opensearch-vs-otlp)), so each key below is
identical in OpenSearch and OTLP — OpenSearch nests it as a JSON path
(`resource.<key>` / `attributes.<key>`), OTLP emits the same key as a Resource
or LogRecord `KeyValue`; the envelope keys become native OTLP LogRecord/Span
fields. Field meanings follow the [XRootD monitoring
spec](https://xrootd.web.cern.ch/doc/dev6/xrd_monitoring.htm).

**Resource** (process-level, from the `=` record and the UDP source):

| Wire field | Canonical key |
| :-- | :-- |
| `&site=` (`all.sitename`) | `resource.service.namespace` |
| `&inst=` (`-n`), else `&pgm=` | `resource.service.name` |
| `@host` / resolved / source IP, with `&port=` | `resource.service.instance.id` |
| `@host` / resolved / source IP | `resource.server.address` |
| `&port=` | `resource.server.port` |
| source IP of the records (no port) | `resource.host.ip[]` (one address; absent if the source is not an IP address) |
| `&ver=` | `resource.service.version` |
| `&pgm=` | `resource.process.executable.name` |
| f-stream `sID` | `resource.xrootd.server.id` |
| header `stod` | `resource.xrootd.server.incarnation` |
| *(not on the wire)* `--site` | `resource.xrootd.site` |

The three `service.*` attributes carry the whole of the server's identity, as
the [OTel service
conventions](https://opentelemetry.io/docs/specs/semconv/resource/service/)
define them. `service.namespace` is the storage cluster and the group the other
two are unique within; **this collector reads `all.sitename` as the cluster
name** (`eosalice`, `eoscms`), not as the WLCG site — which is not on the wire
at all and comes from this collector's own `--site`, emitted as
`xrootd.site`. See [Site, cluster and server
labels](#site-cluster-and-server-labels). `service.name` is the daemon's `-n` name
(`fst`, `mgm`), falling back to the program name, which is what semconv
prescribes for a service that has not been named; `-n` defaults to the
placeholder `anon`, which is treated as unnamed. `service.instance.id` must be
unique per instance of a (namespace, name) pair, so it cannot be `&inst=` —
that is one value for a whole fleet of storage nodes — and is the address and
port instead, which is unique among daemons running at once and stable across
restarts. The f-stream `sID` is unique too but stays 0 until an f-stream record
arrives, so it cannot identify an ident-only document; it keeps its own vendor
key.

**Envelope** (per record, set by `otelBegin`):

| Source | Canonical key |
| :-- | :-- |
| record time (interpolated, see below) | `@timestamp`, `timeUnixNano` |
| receipt time | `observedTimeUnixNano` |
| error flag | `severityNumber` / `severityText` |
| record kind | `eventName` (+ `attributes.event.name`) |
| correlation | `traceId`, `spanId` (+ `attributes.session.id`) |

**Record times are interpolated within their reporting window.** The wire
carries only window boundaries (the f-stream `isTime` record's `tBeg`/`tEnd`
plus its record count; the t-stream's window timing marks (`XROOTD_MON_WINDOW`)), but records are
appended to the server's buffer in time order, so each record's time is
estimated by linear interpolation over its position in the packet. Event
times, `xrootd.operation.start_time`, span start/end and
`xrootd.operation.duration` (a fractional-seconds number) therefore carry
sub-window, millisecond-formatted *estimates* — accurate to well under the
flush interval, rather than collapsing onto the window boundary (which used
to make every open/close pair reported in one window compute a zero
duration). The window endpoints themselves have one-second wire granularity.

**`u` — user login (`MAPUSER`), descriptor `<prot>/<user>.<pid>:<sfd>@<host>` + CGI:**

| Wire field | Canonical key |
| :-- | :-- |
| `<prot>` | `attributes.network.protocol.name` (+ `url.scheme` if `http`/`https`) |
| `<user>` | `attributes.user.name` (token `&n=` preferred when present) |
| `@host` / `&h=` | `attributes.client.address` (first real hostname) |
| `&a=` (numeric IP) | `attributes.network.peer.address` (or `client.address` if no name) |
| `&h=` | auth-reported client host — name candidate for `client.address` |
| `&n=` | `attributes.user.id` (login DN; token `&s=` wins) |
| `&p=` | `attributes.xrootd.auth.method` |
| `&o=` | `attributes.xrootd.vo` (only if the auth method conveys a VO) |
| `&o=` | `attributes.xrootd.auth.organization` (as sent, for each auth method) |
| `&m=` | `attributes.xrootd.auth.moninfo` (`XrdSecEntity::moninfo`) |
| `&r=` | `attributes.user.roles[]` |
| `&g=` | `attributes.xrootd.groups` |
| `&x=` | `attributes.user_agent.name` (executable; else `xrootd`) |
| `&R=` | `attributes.user_agent.version` (client release) |
| `&y=` | `attributes.user_agent.original` (XRD_MONINFO) |
| `&S=` | `attributes.xrootd.client.site` |
| `&I=` | `attributes.network.type` (`ipv4`/`ipv6`) |
| — | `attributes.network.transport` = `tcp` (constant) |

**`d` / `i` — path & appinfo dictionaries:**

| Stream | Wire field | Canonical key |
| :-- | :-- | :-- |
| `d` (`MAPPATH`) | `<lfn>` | `attributes.file.path` (+ `file.name`/`file.directory`/`file.extension`) |
| `i` (`MAPINFO`) | `<appinfo>` | `attributes.xrootd.app` (only when it differs from `&y=`) |

**`T` — token (`MAPTOKN`):**

| Wire field | Canonical key |
| :-- | :-- |
| `&s=` | `attributes.user.id` (subject; preferred over login `&n=`) |
| `&n=` | `attributes.user.name` (mapped username; preferred over descriptor) |
| `&o=` | `attributes.xrootd.vo` (preferred over the `u` auth `&o=`) |
| `&r=` | `attributes.user.roles[]` |
| `&g=` | `attributes.xrootd.groups` |
| `<user>` of the `u` record | `attributes.xrootd.login.name` (only for a session with a token) |
| `&n=` of the `u` record | `attributes.xrootd.login.id` (only for a session with a token) |

These attributes have no name in the semantic conventions, except `host.ip`:

- `host.ip` is the semantic-convention attribute for the IP addresses of a
  host. `server.address` stays the name of the server. `network.peer.address`
  is not correct here, because the collector is not a peer of a file operation.
- `xrootd.auth.organization` is `&o=` without the gate of `xrootd.vo`. The two
  are equal when the authentication method gives a VO. A token changes
  `xrootd.vo`, and does not change `xrootd.auth.organization`.
- `xrootd.auth.moninfo` is free text which a security plugin or the site sets.
- A token replaces `user.name` and `user.id`. `xrootd.login.name` and
  `xrootd.login.id` then keep the values of the login. `xrootd.login.name` is
  present for each session with a token, and absent without one.

**`U` — SciTags experiment/activity (`MAPUEAC`):**

| Wire field | Canonical key |
| :-- | :-- |
| `&Ec=` | `attributes.scitags.experiment_id` (+ `scitags.experiment` name via registry) |
| `&Ac=` | `attributes.scitags.activity_id` (+ `scitags.activity` name via registry) |

**`f` — file stream (`MAPFSTA`) → `xrootd.read`/`xrootd.write` / `xrootd.session` docs:**

| Record | Wire field | Canonical key |
| :-- | :-- | :-- |
| `isTime` | tBeg / tEnd / nRecs / sID | per-record time interpolation / `resource.xrootd.server.id` |
| `isOpen` | fsz / RW / lfn / user | `attributes.file.size`, `.xrootd.file.read_write`, `.file.*`, → identity |
| `isClose` (`xfr`) | read/readv/write bytes | `attributes.xrootd.{read,readv,write}_bytes` |
| `isClose` (`ops`) | op counts, readv segs, min/max | `attributes.xrootd.{read,readv,write}_{ops,min,max}`, `.readv_segs`, `.readv_segs_{min,max}` |
| `isClose` (`ssq`) | Σx² | `attributes.xrootd.{read,readv,rsegs,write}_sumsq` |
| `isClose` | derived | `event.name`, `.operation.name`, `.operation.state`, `.open_seen`, `.forced_close`, `.operation.duration`, `.is_local` |
| `isClose`/`isError` | kXR error code | `attributes.error.type`, `.xrootd.error.code` |
| `isDisc` | session rollup | `attributes.xrootd.session.{files,reads,writes,errors,read_bytes,readv_bytes,write_bytes,start_time,end_time,duration,start_time_source,recent_files}` |

**`t` — t-stream (`MAPTRCE`, `--traces`):**

| Record | Wire field | Canonical key / `eventName` |
| :-- | :-- | :-- |
| read / write | offset, length | `attributes.xrootd.io.offset`, `.xrootd.io.length`; `xrootd.io.read`/`xrootd.io.write` |
| readv / readu | file dictid | `attributes.file.*`, `.xrootd.file.id`; `xrootd.io.readv` |
| open | fsz | `attributes.file.size`; `xrootd.io.open` |
| close | read/write bytes | `attributes.xrootd.{read,write}_bytes`; `xrootd.io.close` |
| disc | duration, user | `attributes.xrootd.session.{start_time,end_time,duration}` + identity; `xrootd.io.disconnect`. Also dates the session document's login exactly (see [Session times](#session-times)) |
| appid | 12-byte app id | `attributes.xrootd.app`; `xrootd.io.appid` |
| window | time | (sets envelope time; no document) |

**`g` — g-stream (`MAPGSTA`, `--gstream`) → `xrootd.gstream`:**

| Wire field | Canonical key |
| :-- | :-- |
| provider (top byte of sID) | `attributes.xrootd.gstream.provider` |
| record body (JSON/CGI line) | `attributes.xrootd.gstream.data` (nested object; a string under OTLP if unparseable) |

The g-stream reaches the collector in one of two on-wire shapes. The built-in
providers (`ccm`, `oss`, `http`, `pfc`, `TcpMon`, `Throttle`, `Tpc`) default to
the **binary** `XrdXrootdMonGS` framing (`dest ... <collector>` on the
`xrootd.monitor` line) — the native form. A separate `xrootd.mongstream ... send
json` (or `cgi`) directive instead emits **newline-delimited text**: a header
object (`{"code":"g",...,"gs":{"type":T,"tbeg":..,"tend":..}}`, or none with
`send json nohdr`) followed by each plugin's raw record, one per line. The
collector auto-detects the text form by its leading `{` and decodes it into the
same `xrootd.gstream` events and provider metrics; the provider comes from the
header's `gs.type` (or `unknown` under `nohdr`). Point a `send json` destination
only at a JSON consumer or at this collector — never mix it into a binary sink.

**`r` — redirect (`MAPREDR`, `--redirects`) → `xrootd.redirect`:**

| Wire field | Canonical key |
| :-- | :-- |
| type low nibble | `attributes.xrootd.operation.name` |
| type high nibble | `attributes.xrootd.redirect.kind` (`local`/`remote`) |
| port | `attributes.xrootd.redirect.target.port` |
| host | `attributes.xrootd.redirect.target.address` |
| path | `attributes.file.*` |
| dictid | → identity; `attributes.xrootd.operation.state` = `Redirected` |

**`x` / `p` — FRM stage/purge (`MAPXFER`/`MAPPURG`) → `xrootd.frm`:**

| Wire field | Canonical key |
| :-- | :-- |
| code | `attributes.xrootd.operation.name` (`transfer`/`purge`) |
| `<path>` | `attributes.file.*` |
| `<who>` descriptor | `attributes.network.protocol.name`, `.user.name`, `.client.address` |
| `&sz=` | `attributes.file.size` |
| `&tod=` | envelope time |

Two spec fields are intentionally not emitted: the `=` record's own daemon
login user (internal change-detection only) and the login `&h=` when a
descriptor hostname already won `client.address`.

## Sinks

Documents fan out to any combination of sinks; stdout is used only as the
fallback when no other sink is configured (`-o` always adds a file too):

- **File / stdout** (`-o`, `--bulk`): NDJSON, or the OpenSearch `_bulk` framing
  with `--bulk <index>`. Ship it with an external agent (Filebeat) or `curl`.
- **OpenSearch** (`--os-url`): available when the binary is built with libcurl
  (the build links `CURL::libcurl` if found). Documents are batched and posted
  via the `_bulk` API on that destination's own sink thread; transient failures (network,
  HTTP 429/5xx) are retried with exponential backoff. With `--cache-dir` a body
  that still fails is written to disk and retried later (see
  [Durability and offline caching](#durability-and-offline-caching)). Accepts
  any number of endpoints — see
  [Multiple destinations](#multiple-destinations).
- **OTLP/HTTP** (`--otlp-url`): posts the documents to an OpenTelemetry endpoint
  as OTLP/JSON — logs to `<url>/v1/logs` and, with `--spans`, spans to
  `<url>/v1/traces` — so xrdmoncollect feeds an **OpenTelemetry Collector** or
  **Grafana Alloy** natively; the collector then routes to Loki, Tempo,
  Elasticsearch, Kafka, and so on. The nested `resource`/`attributes` objects are
  re-encoded into the strict OTLP `resourceLogs`/`resourceSpans` envelope with
  typed `KeyValue` attributes (see [Serialization](#serialization)). Batched per
  flush on that destination's own sink thread with retry/backoff. With `--cache-dir` a body
  that still fails is written to disk and retried later (logs and traces cache
  separately under `otlp-logs`/`otlp-traces` subdirectories, since they replay to
  different endpoints); without it a terminal failure drops the body (counted).
  Requires libcurl; `--otlp-insecure` skips TLS verification. This is the
  log/trace analogue of the metrics OTLP push in `XrdHttpMetricsExporter`.
  Accepts any number of endpoints — see
  [Multiple destinations](#multiple-destinations).
- **TCP forward** (`--forward host:port`): streams the same NDJSON over a plain
  TCP connection to a buffering/forwarding frontend — Logstash (`tcp` input),
  Fluentd (`in_tcp`), Vector (`socket` source), or a message-broker bridge. The
  connection is lazily (re)established with a short cool-down; documents
  produced while the consumer is down are dropped (durable buffering is the
  downstream's job). Dependency-free, so it is built even without libcurl.
  Single-destination.

### Multiple destinations

Both HTTP sinks accept any number of endpoints. The `--os-*`/`--otlp-*` options
and their config-file equivalents define the destination named `default`; each
additional one gets an `[opensearch "<name>"]` or `[otlp "<name>"]` section.
The use this exists for is a site keeping its own monitoring while also feeding
a central collector, from one collector instead of two — one UDP ingest, one
correlation state, one memory budget.

```ini
[xrdmoncollect]
port      = 9930
cache-dir = /var/lib/xrootd/moncollect

[otlp "local"]
url = http://alloy.example.org:4318

[otlp "wlcg"]
url   = https://otel.wlcg.example:4318
token = @/etc/xrootd/wlcg.token

[opensearch "site"]
url   = https://opensearch.example.org:9200
index = site-file-ops
```

Section keys are the long-option names without the `os-`/`otlp-` prefix: `url`
(required), `index`, `user`, `pass`, `token`, `insecure`, `datastream` and
`format` (see [Compatible record formats](#compatible-record-formats)),
`ca-file`, `ca-dir` for `[opensearch]`; `url` (required), `token`, `insecure`
for `[otlp]`. An
unrecognised key is a fatal error, as it is for a filter rule.

An `[otlp]` section has three more keys, for a central service such as CERN
MONIT (see DEPLOY.md, "Sending to CERN MONIT"):

| Key | Default | Meaning |
|---|---|---|
| `user`, `pass` | none | Basic authentication. Give both, or neither. `pass = @<file>` reads the file. A `token` (Bearer) wins over them. |
| `attributes` | none | `<name>=<value>, ...`: string attributes which the collector adds to each log record and span of this destination, for example `monit_type=xrootd`, which selects the index in MONIT. An attribute of the document with the same name stays. |
| `spans` | `true` | `false`: send no spans to `/v1/traces` of this destination, for an endpoint which takes only logs. Spans exist only with `spans = true` in `[xrdmoncollect]` (or `--spans`). |

Both `[otlp]` and `[opensearch]` sections also take `ca-file` (a PEM bundle,
which replaces the CA bundle of libcurl) and `ca-dir` (a directory of hashed CA
certificates, which adds to the bundle). Without `ca-dir`, a destination uses
the CA directory of the grid: `X509_CERT_DIR`, else
`/etc/grid-security/certificates` if it exists. Thus an endpoint with a
certificate of a grid CA, such as CERN MONIT (CERN Grid CA), needs no key on a
host with the grid CAs installed.

Destinations with the same `attributes` share one serialization of the
records; each other set of attributes costs one more. A group of destinations
with the same attributes sends a body when one of its destinations is free,
after 2 s, or when the body is large. Thus a slow destination in the group of a
fast one gets many small bodies, one for each round trip of the fast one, and
its queue can overflow. Give a slow endpoint, such as CERN MONIT, attributes of
its own (it has `monit_type` anyway).

**A named section inherits nothing** from the flat keys, not even the index.
Inheriting would make the result depend on whether a value came from the file or
the command line — the two are read in that order — and an inherited credential
would silently POST the site's own OpenSearch password to the central endpoint
on every batch. Every key defaults to what its option defaults to.

Every destination has its own thread, queue, retry state and cache directory,
and every sink metric carries a `destination` label. A destination that is slow
or unreachable can neither stall the collector nor affect the others: its queue
is bounded in bytes and drops its oldest body when full, counted separately from
a drop after a failed POST because the two mean different things — an overflow
says the destination (or its cache) cannot keep up with the input, not that a
disk cache is missing.

Names must start with a letter or digit and may contain only letters, digits,
`_`, `-` and `.`; a name becomes both a directory component under `--cache-dir`
and a Prometheus label value. They are compared without regard to case, and
`default` is reserved for the flat keys.

There is no command-line form. Filter rules have none either, for the same
reason: an ordering rule binding `--otlp-token` to the most recent `--otlp-url`
is exactly the kind of thing that is wrong in production and looks right in a
review.

### Message brokers (`[stomp "…"]`)

A `[stomp "<name>"]` section sends records to a message broker with STOMP 1.2
(ActiveMQ, or RabbitMQ with its STOMP plugin), as the OSG shoveler and FTS do.
It needs no library: the client is in the collector, with TLS from XrdUtils.
Each record is one message, and the collector waits for the receipt of the
broker (`receipt` header) before it takes a message as sent.

```ini
# The per-file records of the OSG collector, to an ActiveMQ topic
[stomp "osg"]
url         = stomp+ssl://broker.example.org:61614
destination = /topic/xrootd.osg
login       = xrdmon
passcode    = @/etc/xrootd/broker.pass
format      = osg

# Each datagram in the message of the OSG shoveler, for an OSG collector
[stomp "osg-bus"]
url         = stomp://broker.example.org:61613
destination = /topic/xrootd.shoveler
format      = shoveler
```

| Key | Default | Meaning |
|---|---|---|
| `url` | (required) | `stomp://host[:61613]`, or with TLS `stomp+ssl://host[:61614]` (also `stomp+tls://`, `stomps://`) |
| `destination` | (required) | `/topic/<name>`, `/queue/<name>`, and for RabbitMQ `/exchange/<name>[/<key>]`, `/amq/queue/<name>`; a bare name is a topic, or a queue with `queue = true` |
| `login`, `passcode` | none | The login of the `CONNECT` frame; `passcode = @<file>` reads the file |
| `vhost` | the host of the URL | The `host` header (virtual host of the broker) |
| `ca-file`, `ca-dir`, `cert`, `key`, `insecure` | system CA | TLS. With `cert` and `key`, the broker can take the identity from the certificate, and `login` can be empty. Without `cert`, the TLS code of XrdUtils sends the grid proxy (`X509_USER_PROXY` or `/tmp/x509up_u<uid>`) if one exists |
| `content-type` | `application/json` | The OSG shoveler sends `text/plain` |
| `persistent` | false | `persistent:true` on each message: the broker keeps it over a restart |
| `heartbeat` | 30 | STOMP heart-beat in seconds (0: none) |
| `format` | `otel` | `otel` (the documents), `osg`, `wlcg`, `fts-tpc` (see [Compatible record formats](#compatible-record-formats)), or `shoveler` |

`format = shoveler` sends each received datagram, not a record, as the OSG
xrootd-monitoring-shoveler does: `{"remote":"<ip>:<port>","version":
"xrdmoncollect-<version>","data":"<base64 of the datagram>"}`. An IPv6 address
has brackets, and an IPv4-mapped address has the IPv4 form. A datagram from a
loopback address gets the address from which this host connects to the broker,
as for the XSHV frames (see [Shoveler mode](#shoveler-mode-reliable-tcp-transport)).
A collector can thus decode the datagrams and also give them to an OSG collector.
In shoveler mode, `shovel = stomp` (or `--shovel stomp`) sends the datagrams
only to the `[stomp]` sections, which must all have `format = shoveler`; the
collector then works as the OSG shoveler.

Each destination has its own queue, thread and disk cache
(`<cache-dir>/stomp-<name>`), as the HTTP destinations. A body of the queue
has the records of one or two seconds, which the client sends in one window of
frames and then waits for their receipts. If the broker does not confirm them,
the body goes to the disk cache from the first message which it did not
confirm, and the collector sends the cache again, oldest first, when the broker
is back. Delivery is thus at least once: after a failure in the middle of a
cached body, some messages arrive two times. A message which the broker refuses
with an `ERROR` frame is put into quarantine (a `.rejected` file) and counted in
`stomp_dropped_total`. The metrics are `xrootd_collector_stomp_*` (and
`xrootd_shoveler_stomp_*` in shoveler mode), with the label `destination`:
`messages_total`, `failures_total`, `dropped_total`, `overflow_total`,
`queue_bodies`, `queue_bytes`, `connected`, `cache_files`, `cache_bytes`.

Not tested: TLS against a real ActiveMQ or RabbitMQ broker (only against the
test broker of `tests/end-to-end/monitoring/stomp-server.py`). A DNS lookup of
the broker cannot be cancelled at shutdown.

### Compatible record formats

The canonical document (OpenTelemetry form) is the main output. Some
consumers read the records of other tools, for example the dashboards of the
OSG pipeline (shoveler, message bus, collector, MONIT) and of FTS (File
Transfer Service). For these consumers, a destination can ask for a
compatible record format. The formats are an addition to the canonical
output: they do not change it. The records come from the canonical document
alone (`XrdMonCompat.{hh,cc}`), so a format cannot know more than the
document.

| Format | Record | Made from |
| :-- | :-- | :-- |
| `otel` (default) | The canonical document | Each document |
| `osg` | The per-file record of the Go OSG collector (`CollectorRecord`, `collector/correlator.go` of `xrootd-monitoring-shoveler`) | A file close (`xrootd.read`, `xrootd.write`) |
| `wlcg` | The WLCG form of that record (`WLCGRecord`, `collector/wlcg_converter.go`) | A file close |
| `fts-tpc` | A third-party copy with the field names of the FTS "transfer complete" message | A g-stream document of the provider `tpc` (needs `--gstream`) |

Where the format is set:

| Destination | Key or option |
| :-- | :-- |
| File or stdout (`-o`) | `--format <name>`, or the key `format` |
| TCP forward (`--forward`) | `--forward-format <name>`, or the key `forward-format` |
| `[opensearch "<name>"]` | The key `format` of the section |
| OTLP | None. An OTLP destination always gets the canonical documents |

- A destination with a format other than `otel` gets one record for each
  document which the format has. It gets nothing for the other documents
  (sessions, spans, errors, server identification).
- The collector makes the record of a format one time for each document,
  also when several destinations use the format.
- An unknown format name is an error at the start. The names are case
  sensitive.
- `--bulk` frames the records of the file output as it frames the documents.
- `--wlcg-producer` and `--wlcg-type` (keys `wlcg-producer`, `wlcg-type`) set
  `metadata.producer` and `metadata.type` of the WLCG records. The defaults
  are `cms` and `aaa-ng`, as in the Go collector.

#### Selection of the WLCG records

The Go collector writes a WLCG record when the VO is `cms` or the path starts
with `/store` or `/user/dteam`. Make the same selection with
[filter rules](#document-filtering-filter-):

```ini
[xrdmoncollect]
format = wlcg

[filter "wlcg-vo"]
vo     = ~(^| )cms( |$)
action = keep

[filter "wlcg-path"]
path   = /store/*, /user/dteam/*
action = keep

[filter "not-wlcg"]
event  = *
action = drop
```

A filter rule acts on the document before all destinations. Thus, a drop rule
also removes the document from the other destinations of the collector. Use
a collector of its own for a selection which only one destination must have.

#### `osg`: fields

All the fields are present, with the defaults of the Go collector. The times
are in whole seconds, and the sizes in bytes.

| Field | Source in the document | Note |
| :-- | :-- | :-- |
| `@timestamp` | `observedTimeUnixNano` | RFC 3339, UTC, in seconds |
| `start_time` | `xrootd.operation.start_time` | The time of the close if the open is not known |
| `end_time` | `timeUnixNano` | |
| `operation_time` | `end_time` − `start_time` | |
| `serverID` | `resource.xrootd.server.incarnation` `#` `host.ip[0]` `:` `server.port` | An opaque key of the server incarnation |
| `server_hostname` | `resource.server.address` | Else the address |
| `server`, `server_ip` | `resource.host.ip[0]` | Else `server.address`, else `unknown` |
| `site` | `resource.xrootd.site` (`--site`), else `resource.service.namespace` (`all.sitename`) | Else `UNKNOWN` |
| `user` | `user.name`; with a token, `xrootd.login.name` | Else `unknown` |
| `user_dn` | `user.id`; with a token, `xrootd.login.id` | The part before `::` |
| `host` | `client.address` | Else `unknown` |
| `user_domain` | The last two labels of `client.address` | Absent for an address |
| `vo` | `xrootd.auth.organization` | Each token one time, in the order of the text. Absent if empty |
| `token_subject`, `token_username` | `user.id`, `user.name` | Only for a session with a token |
| `token_org`, `token_role`, `token_groups` | `xrootd.vo`, `user.roles[0]`, `xrootd.groups` | Only for a session with a token |
| `experiment_id`, `activity_id` | `scitags.experiment_id`, `scitags.activity_id` | Absent if 0 |
| `filename` | `file.path` | Else `unknown` |
| `dirname1`, `dirname2`, `logical_dirname` | `file.path` | The rules of `extractDirnames` of the Go collector |
| `filesize` | `file.size` | Else 0 |
| `protocol` | `url.scheme`, else `network.protocol.name` | Else `unknown` |
| `appinfo` | `xrootd.app`, else `user_agent.original` | |
| `ipv6` | `network.type` is `ipv6` | |
| `read`, `read_single_bytes`, `read_bytes_at_close` | `xrootd.read_bytes` | The single reads only |
| `readv` | `xrootd.readv_bytes` | |
| `write`, `write_bytes_at_close` | `xrootd.write_bytes` | |
| `read_operations`, `read_single_operations`, `read_vector_operations`, `write_operations` | `xrootd.read_ops`, `xrootd.readv_ops`, `xrootd.write_ops` | 0 without the `ops` option of the server |
| `read_min`, `read_max`, `read_single_*`, `read_vector_min`, `read_vector_max`, `write_min`, `write_max` | `xrootd.read_min` and the other extremes | See below |
| `read_average`, `read_single_average`, `read_vector_average`, `write_average` | bytes / operations | Whole numbers, 0 without operations |
| `read_vector_count_min`, `read_vector_count_max` | `xrootd.readv_segs_min`, `xrootd.readv_segs_max` | See below |
| `read_vector_count_average` | `xrootd.readv_segs` / `xrootd.readv_ops` | A number with a fraction |
| `HasFileCloseMsg` | — | Always 1, as in the Go collector |

The server sends the smallest and largest sizes only for a file which it
monitors at the level `ops` or higher. At a lower level it sends the counts
with the unset values, 2147483647 (2^31−1) for a size and 32767 for the
segments of a readv. The document leaves out such a pair. The record has the
value of the server again, because the Go collector gives it so: when the
document has the counts and not the pair, the smallest value is the unset
value and the largest is 0.

#### `wlcg`: fields

The WLCG record is made from the `osg` record, as `wlcg_converter.go` does.
A field which the Go collector marks `omitempty` is absent when it is 0,
empty or false.

| Field | Source | Note |
| :-- | :-- | :-- |
| `site_name`, `server_site` | `site` | |
| `fallback` | — | Always `true` |
| `user_dn` | `user_dn` | |
| `user` | The text after the last `CN=` of `user_dn` | Absent without `CN=` |
| `client_host`, `client_domain` | `host`, `user_domain` | |
| `server_host`, `server_ip` | `server_hostname`, `server_ip` | |
| `server_domain` | The last two labels of `server_host` | Empty for an address |
| `unique_id`, `metadata._id` | `spanId` and `traceId` of the document | The form of a UUID, version 8. The same document gives the same id |
| `file_lfn`, `file_size` | `filename`, `filesize` | |
| `read_bytes` | `read` + `readv` | |
| `read_single_bytes`, `read_vector_bytes`, `write_bytes` | `read`, `readv`, `write` | |
| `operation` | `read` if a read moved bytes, else `write` if a write did, else `unknown` | |
| `start_time`, `end_time`, `operation_time`, `ipv6` | The same fields of the `osg` record | |
| `user_protocol`, `vo` | `protocol`, `vo` | Absent if empty |
| The operation fields, `experiment_id`, `activity_id` | The same fields of the `osg` record | Absent if 0 |
| `experiment`, `activity` | `scitags.experiment`, `scitags.activity` | Only with `--scitags` |
| `CRAB_Id`, `CRAB_Workflow`, `CRAB_Retry` | `appinfo` of the form `<id>_<url>/<workflow>_<retry>` | |
| `metadata` | `producer`, `type`, `type_prefix` (`raw`), `host` (the host of the collector), `timestamp` (`observedTimeUnixNano` in ms), `_id` | |

The fields of the site enrichment of the Go collector (`src_site`,
`dst_site`, the site status fields), `record_vo`, `vo_source` and the
`*_sigma` fields are absent. This collector has no CRIC client, and the Go
collector never sets the sigmas.

#### `fts-tpc`: fields

The record has the names of the FTS "transfer complete" message
(`msg-ifce.cpp` of FTS) for what the storage server knows. A field which only
FTS knows is absent, not empty: `job_id`, `file_id`, `vo`, `activity`,
`channel_type`, the checksum and SRM times, and the retries. The TPC record of
the server has no key which FTS also has, so a join with the FTS messages
needs the URLs and the times.

| Field | Source (`xrootd.gstream.data`) | Note |
| :-- | :-- | :-- |
| `src_url`, `dst_url` | `Src`, `Dst` | |
| `src_hostname`, `dst_hostname` | The host of the URL | No port, no brackets |
| `src_se`, `dst_se` | `<scheme>://<host>` of the URL | |
| `src_protocol`, `dst_protocol` | The scheme of the URL | |
| `protocol` | The scheme of `Dst`, else of `Src` | |
| `t_channel` | `<src_hostname>__<dst_hostname>` | |
| `file_size`, `f_size` | `Size` | |
| `tr_bt_transfered` | `Size` | Only when `RC` is 0 |
| `timestamp_tr_st`, `tr_timestamp_start` | `Xeq.Beg` | Milliseconds since the epoch |
| `timestamp_tr_comp`, `tr_timestamp_complete` | `Xeq.End` | Milliseconds since the epoch |
| `transfer_time`, `operation_time` | `End` − `Beg` | Milliseconds |
| `throughput` | `Size` / (`End` − `Beg`) | Bytes per second. −1 if the time is not more than 0 |
| `nstreams` | `Xeq.Strm` | |
| `transfer_type` | `Xeq.Type` | `pull` or `push` |
| `ipver` | `Xeq.IPv` | `ipv4` or `ipv6` |
| `t_error_code` | `Xeq.RC` | The exit code of the copy for xroot, the HTTP status for HTTP |
| `t_final_transfer_state`, `t_final_transfer_state_flag` | `RC` is 0 | `Ok` and 1, else `Error` and 0 |
| `endpnt` | `resource.service.instance.id` | The server which made the report |

#### Differences from the Go collector

A parity run fed the same packets to the Go collector (`cmd/collector`, at
`1b98a36`) and to `xrdmoncollect --format osg` and `--format wlcg`: the real
packets of `tests/use_case` and `parser/packet_samples_test.go` (2229 file
closes), and a set of packets with logins, a token and SciTags. The records
of the two collectors agree on all other fields. These differences remain:

- **Times.** The Go collector gives the open the start of its packet window,
  and the close the end of its window. This collector gives each record a
  time in its window (see [Monitoring stream field
  mapping](#monitoring-stream-field-mapping)). Thus `start_time`, `end_time`
  and `operation_time` can differ by up to the length of a window: 1 s for
  most records of the run, and 55 s for one packet.
- **`user` without a login.** For a file whose session has no `u` record, the
  Go collector gives the user dictid in hexadecimal. The document has no
  dictid, so the record has `unknown`.
- **`serverID`.** The Go collector uses the source address and port of the
  datagram. This record uses the address and the port of the server
  (`server.port`). Both are opaque keys of one server incarnation.
- **`server_hostname`.** Without DNS enrichment, the Go collector gives the
  address. This record gives the name of the server identification record.
- **`server_domain` (WLCG).** The Go collector takes the last two labels of
  an address too (`239.167` for `129.93.239.167`). This record has an empty
  domain for an address.
- **`unique_id` (WLCG).** The Go collector makes a random UUID. This one comes
  from the document, so a replay of a document gives the same id.
- **`@timestamp`.** The Go collector writes its local time with nanoseconds.
  This record has UTC to the second.
- **`read_vector_count_average`.** The Go collector writes 0 as an integer,
  this record as `0.0`. The value is the same. With a dynamic mapping, a first
  integer value can make the field an integer field.
- **Selection.** For a path which the WLCG rules select, the Go collector
  writes the WLCG record and no OSG record. Here each destination gets the
  format which it asks for.

The Python OSG collector (`xrootd-monitoring-collector`) has other names and
times in milliseconds. This collector does not make its record.

### Authentication

Both HTTP sinks authenticate to their endpoint:

- **Basic auth**: `--os-user`/`--os-pass` for OpenSearch, and the keys `user`
  and `pass` of an `[otlp "<name>"]` section, sent as `Authorization: Basic`.
- **Bearer token** (both sinks): `--os-token` / `--otlp-token`, sent as
  `Authorization: Bearer <token>` on every request. This is the usual scheme for
  OTLP collectors (Grafana Alloy, a gateway OTel Collector) and for token-secured
  OpenSearch. For OpenSearch a bearer token takes precedence over basic auth if
  both are configured (they share the `Authorization` header).

A token given as `@<file>` is read from that file (trailing whitespace stripped)
instead of being taken literally, so the secret stays out of `ps`/argv; a
config-file value (a `[xrdmoncollect]` `os-token`/`otlp-token` key in a
mode-`0600` file) works the same way. The TCP `--forward` sink is a plain socket
with no application-layer auth — put it behind a trusted network or a TLS proxy.

The **shovel channel** authenticates with its own shared secret: the shoveler
sends `--shovel-token` in the XSHV hello and the collector, when `--tcp-token`
is set, requires a constant-time match before accepting any frames (rejections
are counted in `xrootd_collector_tcp_auth_failures_total`). Both accept
`@<file>`. Without `--tcp-token` the collector accepts any well-formed hello —
acceptable inside a trusted network, but set the token when the port is
reachable from outside the cluster. The channel itself is plain TCP (no TLS);
route it through a trusted network or a TLS tunnel if it must cross one.

## Configuration

### Command-line options

An abbreviated reference. The authoritative list is `xrdmoncollect --help` and
`man 8 xrdmoncollect`, whose synopsis is complete.

```
xrdmoncollect [-c <file>] -p <port> [-b <bindaddr>] [-o <file>] [--bulk <index>]
              [--os-url <url> [--os-index <name>] [--os-user <u>]
               [--os-pass <p>] [--os-token <t>] [--os-insecure] [--os-datastream]]
              [--otlp-url <url> [--otlp-token <t>] [--otlp-insecure]]
              [--cache-dir <dir>] [--forward <host:port>]
              [--metrics-port <p>] [--site <name>]
              [--tcp-port <p> [--tcp-token <t>]]
              [--shovel <host:port> [--shovel-token <t>] [--spool-max <sz>]]
              [--flush-count <n>] [--flush-secs <n>] [--rcvbuf <sz>]
              [--queue-depth <n>] [--max-memory <sz>] [--debug] [-v]

  -c <file>        load options from an INI config file, plus any
                   [filter "<name>"] document rules and
                   [opensearch|otlp "<name>"] destinations (see Configuration)
  -p <port>        UDP port to listen on (long form: --udp-port; required
                   unless --tcp-port is given)
  -b <bindaddr>    address to bind (default: all interfaces, dual-stack)
  --tcp-port <p>   also accept UDP packets encapsulated over TCP from remote
                   collectors running in shoveler mode
  --tcp-token <t>  shared secret shovelers must present; @<file> reads it from
                   a file (default: accept any connection)
  --shovel <h:p>   shoveler mode: relay received UDP packets over TCP to a
                   central collector's --tcp-port instead of decoding them
  --shovel-token <t> shared secret for the --shovel connection; @<file> reads
                   it from a file
  --spool-max <sz> cap the shovel disk spool under --cache-dir, evicting the
                   oldest buffers (K/M/G; default 1G; 0=unbounded)
  -o <file>        append output to <file> (default: stdout unless a network sink)
  --bulk <index>   write OpenSearch _bulk format to the file/stdout sink
  --format <name>  records of the file/stdout sink: otel (default), osg, wlcg
                   or fts-tpc (see "Compatible record formats")
  --forward-format <name> the same, for the --forward sink
  --wlcg-producer <name>  metadata.producer of a wlcg record (default: cms)
  --wlcg-type <name>      metadata.type of a wlcg record (default: aaa-ng)
  --os-url <url>   POST documents to an OpenSearch cluster's _bulk API
  --os-index <n>   index/data-stream name (default: xrootd-file-ops)
  --os-user <u>    basic-auth user
  --os-pass <p>    basic-auth password
  --os-token <t>   bearer token (Authorization: Bearer); wins over basic auth;
                   @<file> reads the token from a file
  --os-insecure    skip TLS certificate verification
  --os-datastream  target is a data stream (use the "create" bulk action)
  --otlp-url <url> POST OTLP/JSON to an OTel collector (logs -> /v1/logs,
                   spans -> /v1/traces with --spans)
  --otlp-token <t> bearer token (Authorization: Bearer); @<file> reads it from
                   a file
  --otlp-insecure  skip TLS verification for the OTLP endpoint
  --cache-dir <d>  cache _bulk bodies that fail to POST under <d> and retry them
                   (oldest-first, replayed on startup; default: off = drop)
  --forward <h:p>  also stream documents as NDJSON over TCP to host:port
  --flush-count <n> packets per receive batch / one batch -> one POST (def 500)
  --flush-secs <n>  hand off a partial batch after N seconds (default: 5)
  --rcvbuf <sz>     kernel UDP receive buffer, SO_RCVBUF (K/M/G; default 16M)
  --queue-depth <n> receive->serialize batches in flight (default: 64)
  --metrics-port <p> serve aggregated metrics over HTTP on port <p>
  --site <name>    tag everything this collector emits with a site: a site
                   label on every metric series and xrootd.site on every
                   document (default: none, and nothing is tagged)
  --max-memory <sz>  cap total process memory at ~<sz> bytes, evicting the
                     least-recently-used correlation entries to meet it
                     (K/M/G suffix; default 1G; 0=unbounded). Best-effort:
                     only the correlation state can be evicted
  --max-entries <n>  optional hard cap on correlation entries (0=off)
  --server-ttl <s>   reclaim a server incarnation idle for >s seconds
                     (default 86400; 0=never)
  --file-ttl <s>     expire an open-file entry untouched for >s seconds (a
                     leaked open whose close record was lost; default 0=off).
                     Only applied to servers reporting isXfr records
                     ("xfr" on xrootd.monitor fstat); set it to at least 3x
                     the server's xfr reporting period
  --user-ttl <s>     drop a user entry <s> seconds after its disconnect was
                     reported (default 300; 0=never). The entry outlives the
                     disconnect only so a straggling close can still resolve
                     its identity against it
  --app-ttl <s>      remove the series of a client program (the app label
                     of app_io_bytes_total) with no data for <s> to 2*<s>
                     seconds (default 3600; 0=never)
  --user-idle-ttl <s> drop a still-connected user entry idle for >s seconds
                     and holding no open files (default 21600; 0=off).
                     Covers a lost isDisc record, but an idle client is
                     legitimate: set too low, a live session loses its
                     identity and is reported as an instant. Watch
                     session_starts_total{source="disconnect"} and
                     expired_users_total{reason="idle"} together
  --state-file <f>   save the correlation state on shutdown and reload it on
                     startup (default: $STATE_DIRECTORY/xrdmoncollect-state.json
                     under systemd, else off; an empty value disables)
  --state-ttl <d>    discard a state snapshot older than this on reload
                     (s/m/h/d suffix; default 15m)
  --pid-file <f>     write the pid of the collector to <f> at the start, and
                     remove <f> at the exit
  --scitags <src>  SciTags registry (file path or http(s):// URL) mapping
                   experiment/activity ids to names
  --scitags-refresh <s> re-fetch a URL registry every <s> seconds (default 3600)
  --no-resolve     do not substitute the local FQDN / public address for
                   loopback addresses and localhost names
  --sessions       correlate per-session activity and emit a session document
                   per client disconnect (off by default)
  --spans          also emit OpenTelemetry span documents alongside the logs
                   (required for any traces to appear in Tempo/Grafana)
  --traces         emit a document per t-stream I/O record (high volume); with
                   --spans each read/write is a child span under the file span
  --gstream        emit a document per g-stream (plugin) record
  --redirects      emit a document per r-stream redirect record
  --debug          also emit one JSON object per decoded record (debugging)
  -v               print decoder statistics on exit (SIGINT/SIGTERM)
```

### Configuration file

Options may be set in an INI configuration file instead of (or in addition to)
the command line. The file is loaded from the path given with `-c`/`--config`,
or automatically from `/etc/xrootd/xrdmoncollect.cfg` when that file exists (a
missing default path is silently ignored). All keys live in a single
`[xrdmoncollect]` section and mirror the long-option names; **command-line
options override values from the file**. A named-but-unreadable or malformed
file is a fatal error. See `xrdmoncollect.cfg.example` for the full key list.

```ini
[xrdmoncollect]
port = 9930
os-url = https://opensearch.example.org:9200
os-index = xrootd-file-ops
forward = logstash.example.org:5044
metrics-port = 9931
max-memory = 1G
user-ttl = 300
```

The file may additionally carry `[opensearch "<name>"]` and `[otlp "<name>"]`
sections, one per extra sink destination (see
[Multiple destinations](#multiple-destinations)), and any number of
`[filter "<name>"]` sections,
which drop or tag emitted documents and have no command-line equivalent — see
[Document filtering](#document-filtering-filter-). Any other section is
ignored with a warning.

### Server configuration

Point the server's file-stats stream at the collector. **The `xfr` option is
required to get close records** (and therefore file operation documents): without it
the server registers opens but never emits the per-file `isClose` record
(`XrdXrootdMonFile.cc` only assigns the monitor entry when I/O stats are kept).
The `lfn` option adds the path to the open record and `ops`/`ssq` add the
operation counts and sum-of-squares to the close record. The `auth` option
enriches the user dictionary with the authentication method and VO (see the
field table above); without it those fields are simply absent.

The VO path (gsi → VOMS attribute certificate → `XrdSecEntity.vorg` → MAPUSER
`&o=` → `xrootd.vo`) is exercised by the end-to-end test
`end-to-end.monitoring.collector` when the VOMS plug-in is built: it mints a
fake VOMS proxy with `voms-proxy-fake` and asserts `xrootd.vo` appears on the
file operation document.

```
xrootd.monitor all flush 30 fstat 30 lfn ops ssq xfr 1 auth ident 300 \
               dest fstat info user <collector-host>:9930
```

`ops` is what makes `io_total`'s `read`/`readv`/`write` counts move, so without
it the collector reports opens, closes and byte volumes but no IOPS.

`ident 300` is worth setting: the `=` record is what tells the
collector a server's cluster and host name, and it defaults to hourly. Until
it arrives every metric from that server is labelled `cluster="unknown"` with
the numeric address as `server` (see [Site, cluster and server
labels](#site-cluster-and-server-labels)).

`all.sitename` is what names the cluster. This collector reads it as the
storage system (`eosalice`, `eoscms`), not the WLCG site — see [Site, cluster
and server labels](#site-cluster-and-server-labels) for why, and for where the
site comes from instead.

### Tuning `xrootd.monitor` for pipeline resilience

The monitor streams are UDP: once a datagram is larger than the path MTU it is
fragmented at the IP layer, and the loss of any *one* fragment silently drops
the *whole* datagram. Keeping every stream's buffer at or below the MTU is the
single most effective resilience knob on the server side.

**Size every buffer, not just `mbuff`.** Four independent buffer sizes become
UDP datagrams:

| Buffer | Directive option | Default | Streams |
| :-- | :-- | :-- | :-- |
| trace buffer | `mbuff <sz>` | 16K | `t` (I/O traces) |
| fstat buffer | `fbsz <sz>` | **65472** (minimum 1024) | `f` (open/close/xfr) |
| redirect buffer | `rbuff <sz>` | 32K | `r` (redirects) |
| g-stream buffer | `gbuff <sz>` | 32K | `g` (pfc/tpc/oss/... plugin records) |

Until XRootD 6.1 `fbsz` does **not** follow `mbuff`: a cluster that sets
`mbuff 1472` (to fit a 1500-byte MTU) but leaves `fbsz` alone still emits
fstat datagrams of up to 65472 bytes — ~44 IP fragments each, so even a 0.1%
fragment loss rate kills a few percent of the fstat stream, which is exactly
the stream the file operation documents are built from. Newer servers default `fbsz`
to the `mbuff` value when only `mbuff` is given; on older servers set it
explicitly:

```
xrootd.monitor all auth flush io 60s fstat 60s lfn ops ssq xfr 10 \
               mbuff 1400 fbsz 1400 rbuff 1400 gbuff 1400 window 15s \
               dest files fstat io info redir user <collector-host>:9930
```

For a 1500-byte MTU the payload limit is 1472 bytes over IPv4 (28 bytes of
headers) but only **1452 over IPv6** (40+8) — so the once-popular `1472`
fragments *every full packet* on an IPv6 path, and IPv6 fragments are widely
dropped by middleboxes. Use 1400 for dual-stack safety. Do not go far below
that: an open record with a long LFN can reach several hundred bytes, and the
server truncates the LFN so that the record fits the buffer.

**`flush`/`window` bound latency, not loss.** `flush <t>` forces the trace
buffer out even when not full, `fstat <t>` is the file-stats reporting
interval, and `window <t>` is the timestamp granularity inside trace buffers.
Smaller buffers simply flush more often (more, smaller datagrams — fine);
short windows spend buffer slots on window timing marks, so with a small `mbuff`
prefer `window 15s`-ish over very short windows. None of these cause loss by
themselves; fragmentation and receive-buffer overflow do.

**Reading the collector's loss/malformed metrics.** The server does *not*
stamp one packet sequence number per destination: the f-stream and each
g-stream provider run their own independent `pseq` counters, while the map
messages, the r-stream and the t-stream share one. The collector therefore
tracks loss per packet sequence, and the metrics tell them apart:

- `packets_total{cluster,server,stream,provider}` — packets received. `stream`
  is the stream code of the packet header (`=`, `d`, `i`, `T`, `u`, `U`, `p`,
  `x`, `r`, `t`, `f`, `g`; `unknown` for another code). `provider` is the
  g-stream provider (`ccm`, `pfc`, `tcpmon`, `tpc`, `throttle`, `oss`, `http`)
  for `stream="g"`, and empty for the other codes. It divides with
  `packets_lost_total` into a loss percentage per source:
  `100 * sum by(server)(rate(packets_lost_total[5m]))
  / sum by(server)(rate(packets_total[5m]))`. Malformed packets rejected before
  their server is known are not counted here (they land in `malformed_packets_total`),
  so this is the well-formed denominator. `sum(packets_total)` still gives the
  global receive rate.
- `packets_lost_total{cluster,server,sequence,provider}` — pseq gaps. A gap
  belongs to a packet sequence, not to one stream code, so the label is
  `sequence`: `f`, `g` (one sequence for each `provider`), and `map+r+t` for
  the sequence which the map messages, the r-stream and the t-stream share.
  The loss percentage of the shared sequence is
  `packets_lost_total{sequence="map+r+t"} / sum(packets_total{stream!~"f|g"})`.
  Loss concentrated on `f` with `mbuff`-sized `t`
  packets arriving fine is the fragmentation signature above. Loss across
  *all* sequences points at the network or at the collector's receive buffer
  (`rcvbuf`, and `ReceiveBuffer=` in the socket unit — see
  [Running as a service](#running-as-a-service)).
- `malformed_packets_total{server,stream,reason}` — structurally invalid packets:
  `bad_plen`/`short_packet` (truncation or stray traffic on the port),
  `bad_record` (`f`-stream record inconsistencies), `trailing_bytes`
  (`t`-stream payload not a whole number of records), `truncated_string`
  (`r`-stream host:path running past the packet). Run with `--debug` to log a
  diagnostic line (server, stream, reason) for each rejected packet. A
  `xrootd.mongstream ... send json`/`cgi` g-stream (leading `{`) is *not* counted
  here — it is decoded as text g-stream (see above), so it lands in
  `packets_total{stream="g",provider="<provider>"}` like the binary form.
- `unknown_packets_total` — packets with an unhandled stream code (usually
  stray traffic, e.g. a scanner hitting the port).
- `invalid_utf8_strings_total` — wire strings repaired because their bytes were not
  valid UTF-8 (see Limitations). Counts strings, not packets: one record can
  contribute several.

## Deployment and tuning

### Running as a service

A systemd unit, `xrdmoncollect.service`, runs the collector as the `xrootd`
user reading `/etc/xrootd/xrdmoncollect.cfg`:

```sh
# edit /etc/xrootd/xrdmoncollect.cfg, then:
systemctl enable --now xrdmoncollect
journalctl -u xrdmoncollect -f
```

The unit is non-templated (one collector per host). Extra environment can be
supplied via `/etc/default/xrdmoncollect` or `/etc/sysconfig/xrdmoncollect`. The
default UDP port (9930) is unprivileged; for a port below 1024 add
`CAP_NET_BIND_SERVICE` to the unit's `CapabilityBoundingSet`/`AmbientCapabilities`.

The collector can run **co-located** with a server (the common case: the server
reports from the loopback address and the collector substitutes its own FQDN for
`server.address`, see [WLCG field mapping](#wlcg-field-mapping)) or as a **central**
receiver for many servers, each pointed at `<collector-host>:9930`. For a
central receiver, prefer the [shoveler chain](#shoveler-mode-reliable-tcp-transport)
over long-haul UDP: the same unit file works for a shoveler — its config just
sets `shovel = <collector-host>:<tcp-port>` (plus `cache-dir`) instead of the
sink options, and the central host's config sets `tcp-port`.

#### Socket activation

```sh
systemctl enable --now xrdmoncollect.socket
```

`xrdmoncollect.socket` hands systemd the listening sockets
(`ListenDatagram=9930`, and `ListenStream=9931` once uncommented on a central
collector) and the daemon inherits them through the `LISTEN_FDS` protocol. Two
independent benefits, and both are worth having:

- **Restarts stop losing packets.** systemd owns the sockets and holds them
  across the restart, so datagrams queue in the kernel receive buffer and
  shoveler connections queue in the listen backlog while nothing is running.
  Anything that fits in the buffer survives a `systemctl restart`, an upgrade or
  a crash-restart — the same technique HAProxy uses for seamless reloads.
- **`ReceiveBuffer=16M` actually takes effect.** systemd applies it as root, so
  it becomes `SO_RCVBUFFORCE` and is **not** capped by `net.core.rmem_max`. The
  daemon's own `--rcvbuf` tries the same call first, but the shipped unit runs
  as `xrootd` with an empty `CapabilityBoundingSet`, so it falls back to plain
  `SO_RCVBUF` and *is* capped. Under the shipped units the socket unit is the
  only way to exceed that ceiling without also raising `rmem_max` system-wide
  (see [`NETWORK_TUNING.md`](NETWORK_TUNING.md) §2).

The ports in the socket unit must match `udp-port`/`tcp-port` in the config: on
a mismatch the daemon simply binds its own sockets and only the zero-loss
property is lost. Socket activation is **not** available in a container, where
the host's `net.core.rmem_max` becomes the real ceiling unless the container is
granted `CAP_NET_ADMIN`.

### Capacity and tuning

Enable `--metrics-port` and watch the collector's own metrics to size the knobs.
The defaults suit a busy single server; a central collector for many servers may
need larger buffers and a bigger memory budget.

| Symptom (metric) | Knob(s) | Action |
| :-- | :-- | :-- |
| `recv_queue_batches` rides at `--queue-depth`; `packets_lost_total` climbs | `--rcvbuf`, `--queue-depth` | Enlarge the kernel socket buffer and/or the in-flight batch queue so bursts are absorbed instead of dropped. |
| Too many small POSTs, or POST latency too high | `--flush-count`, `--flush-secs` | Larger/longer flush windows trade freshness for fewer, bigger requests; smaller windows lower end-to-end latency. |
| `state_budget_used_ratio` pinned at 1; `evicted_entries_total` climbing, but `process_resident_memory_bytes` well below `memory_cap_bytes` | `--max-memory` | The state budget is binding before memory is: correlation is being dropped with the allowance unspent. Check `state_entries{kind}` for a runaway dictionary before raising the cap. |
| `state_entries{kind="users"}` far above `{kind="files"}` | `--user-ttl`, `--user-idle-ttl`, `--server-ttl` | Finished sessions are accumulating rather than a working set being held. The grace should keep `users` within a few minutes' worth of logins; if it is off, that is why. |
| `expired_users_total{reason="idle"}` climbing, or `session_starts_total{source="disconnect"}` rising with it | `--user-idle-ttl` | The idle backstop is taking *live* sessions: their identity is gone by the time they disconnect, and their duration is reported as zero. Raise it, or set it to 0. |
| `process_resident_memory_bytes` riding just under `memory_cap_bytes` | — | Normal. The loop steers into the top eighth of the cap on purpose; the reserve is for what a 15 s sample cannot see. |
| `memory_floored_total` climbing | — | The cap cannot be met by evicting correlation state: the memory is elsewhere. Look at the OTLP batch (largest non-state consumer when `--otlp-url` is set), the disk cache, and the container's own limit. |
| `post_failures_total` / `otlp_failures_total`, growing `post_cache_files` | `--cache-dir` (+ downstream) | Ensure a cache dir is set so failures spool to disk instead of dropping; investigate the sink. Watch `dropped_bulk_total` for actual loss. Both carry a `destination` label -- check whether one endpoint is failing or all of them. |
| `post_overflow_total` / `otlp_overflow_total` climbing | the destination, or `--cache-dir` | That destination cannot absorb the input rate: its queue filled and dropped its oldest bodies. Distinct from `dropped_*`, which means a POST failed with nowhere to spill. |
| `post_queue_bytes` / `otlp_queue_bytes` pinned near their cap, but no overflow | `--max-memory`, the destination | The queue is doing its job with no headroom left. Either the endpoint is marginal, or too many destinations are dividing one budget — see the `qBytes` formula under [Flow control and queues](#flow-control-and-queues). |
| `otlp_batch_bytes` sawtoothing up to the queue's byte cap | `--flush-secs`, the destination | The accumulator is hitting its byte bound before the 2 s coalescing timer, i.e. input is outrunning the sink rather than merely being bursty. |

**Which stall reaches whom.** A stalled *sink* fills its own bounded queue and
then sheds its oldest bodies. It never slows the serializer and never reaches
the receiver — that isolation is the whole point, since a dead central collector
must not be able to cost a site its own monitoring. Backpressure exists only
between the receiver and the serializer, and what it absorbs there is a slow
*decoder*, first into `--queue-depth` and then into `--rcvbuf`.

So the two knobs no longer size the same thing: `--rcvbuf` (with
`ReceiveBuffer=` in the socket unit, see [Running as a
service](#running-as-a-service)) covers decode stalls and restarts, while
`--cache-dir` covers sink outages. Size each for the longest one you must
survive without loss.

## Consuming the data

### OpenSearch index / data stream

`--os-index` names either a rolling index or a **data stream**. A data stream is
the recommended shape for this append-only, time-series data: pass
`--os-datastream` so the collector uses the `_bulk` `create` action (data
streams reject `index`) and relies on the `@timestamp` every document carries.

A composable index template with an explicit mapping for the dotted
semantic-convention field names (the `resource.*`, `attributes.*`,
and `xrootd.*` keys) is provided in
[`opensearch-template.json`](opensearch-template.json)
(IPs as `ip`, byte counters as `long`, identifiers as `keyword`, strings mapped
to `keyword` by default rather than analyzed `text`). Apply it once before
ingesting; it also creates the data stream backing the `xrootd-file-ops` name:

```sh
curl -s -H 'Content-Type: application/json' \
     -XPUT https://opensearch:9200/_index_template/xrootd-file-ops \
     --data-binary @opensearch-template.json
```

Drop the `data_stream` block from the template (and omit `--os-datastream`) to
use a plain rolling index with an ISM rollover policy instead.

### OpenSearch Dashboards

A ready-to-import OpenSearch Dashboards saved-objects file is provided in
[`opensearch-dashboards.ndjson`](opensearch-dashboards.ndjson): an
`xrootd-file-ops*` index pattern plus a *XRootD File Operations
(xrdmoncollect)* dashboard built on the log records — throughput over time,
read/write rates, VO / auth-method / locality breakdowns, error categories,
operation duration distribution, and top files/users/sites. Import it under **Dashboards
Management → Saved Objects → Import** (or via the API):

```sh
curl -s -u admin:secret -H 'osd-xsrf: true' \
     -XPOST 'https://dashboards:5601/api/saved_objects/_import?overwrite=true' \
     --form file=@opensearch-dashboards.ndjson
```

For the records in CERN MONIT, which come through OTLP and have the same field
paths, import `opensearch-dashboards-monit.ndjson` and
`opensearch-popularity-monit.ndjson` instead. They have the index pattern of the
MONIT tenant `xrootd`; `opensearch-monit.py --tenant <t> --type <monit_type>`
makes them for another tenant (see DEPLOY.md, section 3.4).

Traces (the `--spans` OTLP stream) are not shown here: their natural home is the
tracing backend the OTLP collector feeds (e.g. Tempo or Jaeger), which render
the `traceId`/`spanId` correlation as trace waterfalls.

### Loki / Grafana

The same log records can drive a Grafana dashboard backed by
[Grafana Loki](https://grafana.com/oss/loki/) instead of OpenSearch. Point the
OTLP sink at Loki's OTLP endpoint (optionally through an OpenTelemetry Collector
or Grafana Alloy in between):

```sh
xrdmoncollect -p 9930 --otlp-url http://loki:3100/otlp
```

`xrdmoncollect` appends `/v1/logs` to the OTLP URL, matching Loki's OTLP ingest
path. This requires **Loki ≥ 3.0** with structured metadata and OTLP ingestion
enabled (both on by default in 3.x). Loki promotes only a small set of *resource*
attributes to stream labels — for our records `service.namespace` (the storage
cluster), `service.name` (the daemon's `-n` name) and `service.instance.id`
(its address and port) — and stores everything else, including all event
attributes, as **structured metadata** with dots rewritten to underscores. So the
OpenSearch field `attributes.xrootd.operation.name` becomes the queryable label
`xrootd_operation_name`, and a typical query reads:

```logql
sum by (xrootd_operation_name) (
  count_over_time({service_name="xrootd"} | xrootd_operation_state=~".+" [$__auto])
)
```

`xrootd_operation_state` is set by exactly the close, error and redirect
documents, which makes its presence the way to select concluded operations as a
family now that each names its own operation.

A ready-to-import dashboard is provided in
[`grafana-loki-dashboard.json`](grafana-loki-dashboard.json) — the same panels as
the OpenSearch dashboard (throughput, VO / auth / locality / state
breakdowns, error categories, top files/users/sites, sessions). Import it under
**Grafana → Dashboards → New → Import** and select your Loki data source for the
`DS_LOKI` input. Two panels are approximations, because LogQL lacks the matching
aggregation: *Distinct clients* (no native count-distinct) and *Operation
duration* (p50/p90/p99, standing in for OpenSearch's fixed-bucket duration
histogram).

### Data popularity dashboards

Dataset popularity — which datasets are read, how much, by whom — has been a
long-standing request from the experiments (CMS in particular, for dynamic
data placement and cache/cleanup decisions). Two ready-to-import dashboards
present the same visualizations on each stack, built entirely from the
file operation log records:

- [`opensearch-popularity.ndjson`](opensearch-popularity.ndjson) — *XRootD
  Data Popularity (xrdmoncollect)* for OpenSearch Dashboards; import exactly
  like the file operations dashboard above (it reuses the same `xrootd-file-ops`
  index pattern, so importing both files with `overwrite=true` is fine).
- [`grafana-loki-popularity-dashboard.json`](grafana-loki-popularity-dashboard.json)
  — *XRootD Data Popularity (Loki)* for Grafana on Loki; import and select
  the Loki data source for `DS_LOKI`.

Both follow the same three-zone layout: top-level stats (total bytes read,
active users, distinct datasets/directories), stacked read-volume time series
(by SciTags experiment, by VO, by client site, and bytes vs accesses),
and top-10 leaderboards (datasets by bytes and by accesses, users by bytes,
client sites) with a dataset-activity-over-time panel to catch datasets
suddenly becoming popular.

The dataset dimension comes from the collector's
[`--dataset` capture](#dataset-capture---dataset); without it the
dataset panels stay empty while the directory/user/VO panels still work. The
Loki variant groups by structured metadata, which is comparatively expensive
over long ranges — prefer hours-to-days ranges there (OpenSearch aggregations
handle longer windows better). Collector-health and aggregate-rate panels
stay in the Prometheus dashboards ([below](#aggregated-metrics-prometheus));
the Prometheus metrics deliberately carry no per-dataset labels (unbounded
cardinality), so popularity is a log-analytics concern.

### Aggregated metrics (Prometheus)

With `--metrics-port <p>` the collector also runs a small HTTP exporter that
serves Prometheus metrics aggregated from the decoded records. Unlike the
per-file documents (which belong in a document store), these are bounded in
cardinality and suitable for a time-series database.

Every per-server series carries `{cluster, server}`, both from the `=` identity
record and so provisional until it arrives. A configured `--site` prepends a
`site` label to every series below, including the unlabelled aggregates — see
[Site, cluster and server labels](#site-cluster-and-server-labels) below.

I/O, per cluster and server:

```
xrootd_collector_io_total{cluster,server,op="open|close|read|readv|write"}
xrootd_collector_io_bytes_total{cluster,server,op="read|readv|write"}
xrootd_collector_errors_total{cluster,server,error_type="open|read|write|close|clone|unknown"}
xrootd_collector_app_io_bytes_total{cluster,app,op="read|readv|write"}
```

`rate(io_bytes_total)` is bandwidth and `rate(io_total)` is IOPS, both
`sum by (cluster)` for a whole cluster. The two are not equally available: the
bytes come from the fstat `xfr` block and are always present, while
`io_total`'s `read`/`readv`/`write` counts come from the optional `ops` block
and only move when the server config includes it. `open` and `close` always
tick. `app_io_bytes_total` attributes the same volumes to the client
application (the `i`-stream appid when the site sets one, else the login's
`&x=` executable) and deliberately carries no `server` label — `app × server`
is the one label product here with real cardinality risk.

Redirects, which need `redir` in the servers' `xrootd.monitor` directive:

```
xrootd_collector_redirects_total{cluster,server,kind="local|remote"}
```

Live state and identity:

```
xrootd_collector_files_open{cluster,server}       (gauge)
xrootd_collector_sessions_open{cluster,server}    (gauge)
xrootd_collector_servers{cluster}                 (gauge: servers reporting)
xrootd_collector_server_info{cluster,server,ip,instance_name,program,version}  (gauge, always 1)
```

`servers{cluster}` counts distinct servers, not incarnations, so a server that
restarted is one server also in the short time with two incarnations; a cluster
whose last server went away is parked at zero. `server_info` carries the
identity that would otherwise have to be a label on every series — the daemon's
`-n` name (`instance_name`, from `&inst=`, the same value as the documents'
`resource.service.name`; not `instance`, which Prometheus stamps itself at
scrape time) and which XRootD release it runs.

The collector removes the series of a server when it can get no more data:

- A server has the labels `cluster="unknown"` and its source address as
  `server` until its `=` record comes. The collector then removes the series
  with these labels, and the packets which it counted there are not counted
  again under the name.
- When `--server-ttl` removes the last incarnation of a server, all the series
  with the labels of the server go with it. If the server sends data again, its
  counters start at zero.
- When a server starts again, its counters continue. Its old `server_info`
  series, for example with the old version, is removed.
- `--app-ttl` removes the series of a client program in `app_io_bytes_total`
  which got no data. `expired_series_total{metric}` counts them.

Sessions:

```
xrootd_collector_sessions_total{cluster,server}    (sessions ended)
xrootd_collector_session_starts_total{cluster,server,source="login|connect|first_activity|disconnect"}
xrootd_collector_session_duration_seconds{cluster} (histogram)
```

Read the duration histogram next to `session_starts_total`: a guessed
`disconnect` start makes the duration zero, so the two together say how much
of the distribution is real. `sessions_open` counts live sessions from the
user dictionary, so it stays at zero unless the server's monitor config
includes a `user` destination.

Collector health:

```
xrootd_collector_documents_total{cluster}      (reached at least one sink, after filtering)
xrootd_collector_filtered_documents_total   (documents suppressed by a [filter] rule)
xrootd_collector_stale_opens_total{cluster,server}  (opens dropped: close lost)
xrootd_collector_orphan_closes_total{cluster,server} (closes without an open)
xrootd_collector_packets_total{cluster,server,stream}
xrootd_collector_packets_lost_total{cluster,server,stream}
xrootd_collector_malformed_packets_total{cluster,server,stream,reason}
xrootd_collector_unknown_packets_total      (packets with an unhandled stream code)
xrootd_collector_invalid_utf8_strings_total         (wire strings repaired: bytes were not UTF-8)
xrootd_collector_disconnects_total          (f-stream isDisc records)
xrootd_collector_evicted_entries_total              (entries evicted by the memory budget)
xrootd_collector_reaped_servers_total       (incarnations reclaimed by --server-ttl)
xrootd_collector_superseded_servers_total   (incarnations dropped: the server started again)
xrootd_collector_expired_series_total{metric}
                                            (series removed without data: --app-ttl)
xrootd_collector_expired_users_total{cluster,server,reason}
                                            (user entries expired: reason is
                                             disconnected (--user-ttl) or idle
                                             (--user-idle-ttl))
xrootd_collector_state_entries{kind}        (gauge: entries held, by dictionary:
                                             users/files/paths/infos/tokens/activity)
xrootd_collector_state_budget_bytes         (gauge: setpoint the memory cap enforces)
xrootd_collector_state_budget_used_ratio    (gauge: how full that budget is, 0-1)
xrootd_collector_memory_cap_bytes           (gauge: the --max-memory cap in force)
xrootd_collector_memory_floored_total       (over the cap with the budget at its floor)
xrootd_collector_recv_queue_batches         (gauge: receiver->serializer depth)
process_resident_memory_bytes        (gauge: process RSS -- what --max-memory caps)
```

`documents_total` is counted once per document inside `emitDoc()`, whichever
sink consumes it — so an OTLP-only collector, which never serializes a document
to text at all, counts them exactly as one writing NDJSON does. (It used to
count arrivals at the *text* sink; the meaning changed when the tree sink was
introduced, and the value is unchanged for every configuration that has both.)

`process_resident_memory_bytes` sits in a `process` subsystem rather than
`collector`, matching `process_cpu_seconds_total` from the server, and is
emitted in shoveler mode too.

Records decoded, one counter per stream, all unlabelled:

```
xrootd_collector_trace_records_total        (t-stream)
xrootd_collector_gstream_records_total      (g-stream)
xrootd_collector_redirect_records_total     (r-stream)
xrootd_collector_frm_records_total          (x/p streams)
xrootd_collector_token_records_total        (T map messages)
xrootd_collector_ident_records_total        (=-stream)
```

Sink health. Every series below carries a `destination="<name>"` label, so a
collector feeding several endpoints reports each one separately; aggregate with
`sum by (destination) (...)` or `sum(...)`. The OpenSearch sink:

```
xrootd_collector_post_queue_bodies          (gauge: bodies awaiting the POST)
xrootd_collector_post_queue_bytes           (gauge: bytes awaiting the POST)
xrootd_collector_post_overflow_total        (bodies dropped: queue full)
xrootd_collector_post_failures_total        (OpenSearch _bulk POST failures)
xrootd_collector_post_cache_files                (gauge: cached bodies awaiting replay)
xrootd_collector_post_cache_bytes                (gauge: bytes of cached bodies)
xrootd_collector_post_cache_stored_total         (bodies written to the disk cache)
xrootd_collector_post_cache_replayed_total       (cached bodies replayed)
xrootd_collector_post_cache_rejected_total       (bodies the cluster refused: quarantined)
xrootd_collector_post_dropped_total         (bodies dropped: no/failed cache)
```

and the OTLP sink, the same shape under its own names:

```
xrootd_collector_otlp_queue_bodies          (gauge: bodies awaiting the export)
xrootd_collector_otlp_queue_bytes           (gauge: bytes awaiting the export)
xrootd_collector_otlp_batch_bytes           (gauge: OTLP output accumulated, not yet queued)
xrootd_collector_otlp_overflow_total        (bodies dropped: queue full)
xrootd_collector_otlp_failures_total        (OTLP POST failures)
xrootd_collector_otlp_cache_files           (gauge: cached bodies awaiting replay)
xrootd_collector_otlp_cache_bytes           (gauge: bytes of cached bodies)
xrootd_collector_otlp_cache_stored_total    (bodies written to the disk cache)
xrootd_collector_otlp_cache_replayed_total  (cached bodies replayed)
xrootd_collector_otlp_cache_rejected_total  (bodies the endpoint refused: quarantined)
xrootd_collector_otlp_dropped_total         (bodies dropped: no/failed cache)
```

`*_overflow_total` and `*_dropped_total` are both data loss but say different
things: a dropped body means a POST failed with no disk cache to fall back on
(set `--cache-dir`), while an overflow means the destination — or its cache —
cannot keep up with the input.

With `--tcp-port`, the shovel listener adds:

```
xrootd_collector_tcp_connections_total      (shovel connections accepted)
xrootd_collector_tcp_connections_active     (gauge: currently open)
xrootd_collector_tcp_auth_failures_total    (rejected by the token check)
xrootd_collector_tcp_frames_total           (shoveled datagrams received)
xrootd_collector_tcp_malformed_connections_total        (connections dropped for protocol violations)
xrootd_collector_tcp_bytes_total            (bytes received on shovel connections)
```

A shoveler (`--shovel`) exposes its own, smaller set under the
`xrootd_shoveler_` prefix instead:

```
xrootd_shoveler_packets_total               (UDP datagrams received)
xrootd_shoveler_frames_sent_total           (datagrams relayed to the collector)
xrootd_shoveler_frames_spooled_total        (datagrams written to the disk spool)
xrootd_shoveler_frames_dropped_total        (datagrams dropped: no usable spool)
xrootd_shoveler_connects_total              (successful connect+handshakes)
xrootd_shoveler_connected                   (gauge: collector connection up)
xrootd_shoveler_recv_queue_batches          (gauge: receiver->sender depth)
xrootd_shoveler_spool_files                 (gauge: buffers awaiting replay)
xrootd_shoveler_spool_bytes                 (gauge: spool bytes on disk)
xrootd_shoveler_spool_stored_total          (buffers written to the spool)
xrootd_shoveler_spool_replayed_total        (buffers replayed)
xrootd_shoveler_spool_dropped_total         (oldest buffers evicted by --spool-max)
```

From the `g` (plugin) streams (when `--gstream` data is flowing):

```
xrootd_collector_oss_ops_total{cluster,server,op="..."}
xrootd_collector_oss_slow_ops_total{cluster,server,op="..."}
xrootd_collector_pfc_file_closes_total{cluster,server}
xrootd_collector_pfc_bytes_total{cluster,server,source="hit|miss|bypass|disk|prefetch"}
xrootd_collector_tpc_total{cluster,server,network_protocol_name="xroot|http",type="pull|push",result="ok|error"}
xrootd_collector_tpc_bytes_total{cluster,server,network_protocol_name,type}
xrootd_collector_tpc_seconds_total{cluster,server,network_protocol_name,type}
xrootd_collector_tpc_size_bytes{cluster,network_protocol_name,type}        (histogram)
xrootd_collector_tpc_duration_seconds{cluster,network_protocol_name,type}  (histogram)
xrootd_collector_throttle_io_total{cluster,server}
xrootd_collector_throttle_io_active{cluster,server}   (gauge)
xrootd_collector_http_requests_total{cluster,server,http_request_method="...",http_response_status_code="..."}
```

From the `x`/`p` (FRM) streams:

```
xrootd_collector_frm_events_total{cluster,server,op="transfer|purge"}
xrootd_collector_frm_purge_bytes_total{cluster,server}
```

The `tpc_*` family comes from the `tpc` g-stream, which has one record for
each third-party copy, sent when the copy ends, for copies over root:// and
over HTTP (`network_protocol_name`). Thus `rate(tpc_bytes_total)` shows the volume of the
copies that ended, not their speed: a copy of one hour adds its bytes in one
step. The speed is `rate(tpc_bytes_total) / rate(tpc_seconds_total)`, the
bytes divided by the seconds between the begin and the end in each record. A
server before 6.3 writes the microseconds of these times without leading zeros;
the collector reads a fraction with fewer than 6 digits as a count of
microseconds. The bytes of a copy over HTTP are in no other counter of the
server or of the collector. A server before 6.3 with `oss.localroot` reports
the size 0 for each copy over root://.

`frm_events_total{op="transfer"}` and the `tpc_*` family are the only places the word
"transfer" survives, because they are the only whole-file transfers the
collector sees. Everything else counts individual I/O operations or file
open→close lifecycles, and is named for what it counts.

#### Site, cluster and server labels

`site` is this collector's own, from `--site`; `cluster` is the server's
`all.sitename`, which **this collector reads as the name of the storage
cluster** — `eosalice`, `eoscms`, `eospilot` — and not as
the WLCG site. That is a deliberate reinterpretation, and the reason for it is
that a site holds several storage systems: one `all.sitename CERN-PROD` covers
`eosalice`, `eosatlas`, `eoscms` and `eoslhcb`, and nothing else on the
monitoring wire tells them apart, so `sum by (site)` could never answer what
any one of them was doing. `&inst=` cannot fill the gap either — it comes
solely from the daemon's `-n` flag, defaults to `anon`, and names the role
(`fst`, `mgm`) in a stock EOS deployment, because it also picks the config
file, admin path and pid path.

**The site comes from this collector, not from the wire.** Since nothing a
server reports names its WLCG site, `--site` (or `site =` in the config file)
supplies it, on the deployment model of one collector per site. When set it
becomes a `site` label on every series — including the collector's own
unlabelled aggregates, since it is a global label and therefore leads the
label list — and the `xrootd.site` resource attribute on every document. When
unset, nothing is tagged and there is no `site` label at all; a collector
serving several sites wants the per-server rule in [The site
label](DEPLOY.md#the-site-label) instead.

Note the knock-on effect of reading `all.sitename` as the cluster: other
consumers of the same wire field — notably the MONIT/OSG pipeline, which maps
`&site=` straight to a `site` field — see the cluster name once a deployment
switches, so their mapping has to be adjusted before the switch, not after.

`server` is the same name the documents carry in `resource.server.address`:
the `=` record's advertised host, or the local FQDN for a co-located
server, falling back to the numeric source address with the UDP port stripped.
Naming a server identically in both places is what lets a Grafana panel and an
OpenSearch query talk about the same machine. `cluster` likewise equals
`resource.service.namespace` byte for byte.

Both come from the `=` record, so both flip together when it arrives: before
it a server reads `{cluster="unknown", server="<ip>"}` and after it
`{cluster="eoscms", server="fst-096.cern.ch"}`. Nothing merges the two — the
earlier series simply stops advancing, so `rate()` heals itself while
`increase()` across the flip under-reports.

The window is the server's `xrootd.monitor ... ident` interval, **an hour by
default**. Two things shorten it: `--state-file` persists the identity across
a collector restart, and setting `ident 300` in the server's monitor
directive (see [Server configuration](#server-configuration)) brings it down
to five minutes. A name of only dots — `XrdOucSiteName`'s sanitization of an
all-invalid name — carries no information and reads as `unknown`.

The daemon's `-n` name is not a label on every family: it is a payload label
on `server_info` (`instance_name`), and the same value as the documents'
`resource.service.name`. To break a cluster's I/O down by role, join on it:

```
sum by (instance_name) (
  rate(xrootd_collector_io_bytes_total[5m])
  * on(cluster, server) group_left(instance_name) xrootd_collector_server_info
)
```

Point a Prometheus scrape job at `http://<collector-host>:<p>/metrics`.

Two ready-to-import dashboards sit next to this README, split by what they
answer:

| Dashboard | Question it answers |
|-----------|---------------------|
| [`grafana-collector-dashboard.json`](grafana-collector-dashboard.json) | Is the monitoring pipeline healthy, and is every server feeding it? |
| [`grafana-cluster-dashboard.json`](grafana-cluster-dashboard.json) | What is the storage cluster doing? |

The **collector** dashboard covers ingest and decode rates, packet loss,
correlation memory and queue depth, sink health (POST failures, drops, queue
and disk-cache backlog for both the OpenSearch and OTLP sinks), and shovel
transport — collector TCP connections and shoveled-datagram rates plus
per-shoveler pipeline, spool backlog and connectivity, for which you scrape
the shovelers' own `--metrics-port` with the same Prometheus. Two tables are
worth knowing about: *Packets by server and stream* gives one row per server
and one column per stream code, so a server sending traffic but no `f`
records — whose file operations can therefore never be correlated — shows up as a
red cell rather than as a quiet absence; and *Server inventory* lists each
live server's advertised identity, including the XRootD version it runs.

The **cluster** dashboard covers throughput and file operations, open files
and sessions, session duration and how each session's start time was
resolved, errors by category, redirects, and the `g`/`x`/`p`-stream backends
(HTTP, TPC, PFC, OSS, throttle, FRM).

Import either in Grafana (*Dashboards → New → Import*), then pick the
Prometheus data source that scrapes the collector. **Site**, **Storage
cluster** and **Server** variables multi-select what to show, and every
dashboard carries a link dropdown to its siblings.

Per-user, per-VO and per-dataset detail is deliberately absent from both: no
Prometheus metric carries those labels, since one series per user would be
unbounded. That view lives in the document stream — see [Loki /
Grafana](#loki--grafana) below.

## Limitations

- Process memory is bounded by `--max-memory`, and correlation state
  additionally by `--max-entries` and the TTLs (see
  [Correlation state](#correlation-state)). A dropped entry merely yields a
  document missing that field, or an orphan close. Read
  `process_resident_memory_bytes` against
  `xrootd_collector_memory_cap_bytes` for the process, and
  `xrootd_collector_state_budget_used_ratio` for whether the state budget is
  the binding constraint; evictions are counted in
  `xrootd_collector_evicted_entries_total`, expired sessions in
  `xrootd_collector_expired_users_total{reason}` and reclaimed incarnations in
  `xrootd_collector_reaped_servers_total`.

  The two are read together: a utilisation pinned at 1 with evictions climbing
  *while resident memory sits well below its cap* means the budget is binding
  before memory is, and correlation is being thrown away with the allowance
  unspent.
- The memory cap is best-effort, and the collector aims just under it rather
  than at it — the loop holds the top eighth of the cap in reserve for what a
  15s sample cannot see. Only the correlation state can be *evicted*, but a
  control tick that finds the process over its cap also asks the output
  accumulators to release what they hold — they ship immediately instead of
  waiting to coalesce, at most once per 15s tick. What remains over the cap
  after that is memory the collector does not own at all, and it reports
  `xrootd_collector_memory_floored_total` rather than evicting correlation
  state it still needs. Use a cgroup limit (`MemoryMax=`) if you need a hard
  bound — set **above** `--max-memory`, not equal to it.
- A destination that cannot keep up loses data rather than slowing the collector
  down. Its queue is bounded in bytes, and a full queue drops its oldest body
  (`xrootd_collector_post_overflow_total` /
  `xrootd_collector_otlp_overflow_total`, labelled by `destination`). This is
  deliberate — the alternative is one slow endpoint throttling every other sink
  and, eventually, the UDP socket — but it means a destination whose throughput
  is chronically below the input rate needs fixing, not tuning: set
  `--cache-dir` so failures spool, and watch the overflow counters.
- Strings that are not valid UTF-8 are repaired, not rejected. XRootD carries
  path and identity bytes verbatim, and JSON is defined over Unicode, so a file
  named in some other encoding has no faithful representation in the output.
  Every string is checked as it arrives off the wire and each byte that is not
  part of a well-formed sequence is replaced with U+FFFD, counted in
  `xrootd_collector_invalid_utf8_strings_total`. The document is emitted with one
  mangled field rather than dropped, and the repair happens once, before the
  descriptor is split — so the document, the state file and the metric labels
  all carry the same bytes. A non-zero rate means something upstream is naming
  files in another encoding; it is not packet loss and not a collector fault.
- UDP is lossy: a lost open record yields an orphan close
  (`xrootd_collector_orphan_closes_total{cluster,server}`); a lost close leaves a
  stale open, reclaimed at that user's disconnect or by `--file-ttl` and
  counted in `xrootd_collector_stale_opens_total{cluster,server}`; a lost map
  record yields a document without identity/path. Each packet sequence has its
  own sequence number (header `pseq`) — the f-stream and each g-stream
  provider count independently, while the map messages, the r-stream and the
  t-stream share one — so the collector estimates loss from forward gaps per
  sequence:
  `xrootd_collector_packets_lost_total{cluster,server,stream}` and the `-v`
  `lost=` count.
  (Reordering, a small backward step, is not counted as loss. A disconnect
  overtaking its session's final closes can make the sweep drop opens whose
  closes arrive right after, turning them into orphan closes — already their
  fate had the reorder hit the closes directly.) A frequent root cause of
  systematic loss is IP fragmentation of full monitoring packets — buffer
  sizes above 1452 bytes fragment on 1500-MTU IPv6 paths (see
  [NETWORK_TUNING.md](NETWORK_TUNING.md), section 4). The
  [shoveler chain](#shoveler-mode-reliable-tcp-transport) confines this to the
  local hop; its own TCP leg is lossless except for the un-acked kernel-buffer
  window when the collector dies abruptly (see the caveat there).
- Sub-window record times (event times, operation start/duration, span
  start/end) are linear interpolation estimates over each record's position in
  its reporting window, not measured values; only the window boundaries are on
  the wire (with one-second granularity). Durations of operations much shorter
  than the flush interval are therefore approximate, but no longer collapse to
  zero.
- The `f` stream drives the file operation correlation state. The `t` (per-I/O trace)
  records reuse that state read-only to stamp each record with its file's
  `traceId`/`spanId` (see `--traces`), but do not themselves build correlation
  entries; the `g` (plugin) stream is decoded enough to be counted and
  optionally emitted, but is not joined into the file operation correlation.
