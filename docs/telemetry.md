# Native telemetry

Telemetry is off until a build selects an enabled configuration. The evaluator's default
path does not allocate a trace, queue an event, read the wall clock, or use a sink. When
enabled, the sampler makes one decision per build, rather than sampling individual
operations so that a retained trace has a coherent dependency graph. This is the same
sampling trade-off that made [Dapper](https://research.google/pubs/dapper-a-large-scale-distributed-systems-tracing-infrastructure/)
practical at high volume.

## Configuration and trace views

A build snapshots the configuration at entry: its `telemetry=` argument wins over the
context override from `telemetry.use()`, which wins over the global default. The native
extension stores the scoped override in a CPython context variable; asynchronous tasks can
use distinct configurations and newly created tasks inherit their creating context. Changing
the global setting does not change an in-flight build.

The bound generation method retains the interpreter's controls, not the current
choice of configuration. Each call checks its explicit override, then the active
context, then the global recording flag. The flag reflects both enablement and
a nonzero sampling rate. Reading an inactive scope avoids copying the configuration
or taking ownership of its sink. A [captured context](../tests/python/test_telemetry.py)
can still enable tracing after its original `use` block exits and the global
configuration changes.

A retained build has a trace ID and an independent build ID. `Generated.trace` is a
dictionary containing the build status, spans, events, metrics, and actual dependency
edges. `MemorySink.records` exposes the same dictionaries, including failed builds.
Compare the error's `trace_id` to find the failed build. A dependency with
`discovered=True` was first selected at evaluation, not from a declared edge. Span
timestamps share a UTC anchor, while durations use a monotonic clock. A metric is a
per-build observation; instrumented operation durations may include work in child scopes.

Finishing a build submits its native record to the sink immediately. A successful
`Generated` retains that completed record and creates the Python dictionary on the first
`.trace` access. Later reads return that dictionary. Each `MemorySink.records` call creates
an independent snapshot, so editing a Python dictionary leaves queued exports intact.
To measure the cost of consuming traces in Python, include the first `.trace` read in the
timed operation. See the [paired workloads](../benchmarks/README.md).

The [recorder](../src/telemetry/telemetry.cpp) copies dynamic labels into storage
owned by the build. Repeated labels can share the same bytes after a full spelling
comparison. This keeps names valid after the document is released, including while
a sink flushes on another thread. This distinction between recording and encoding
also appears in [Hindsight](https://www.usenix.org/conference/nsdi23/presentation/zhang-lei);
Syntwine still makes its sampling decision at build entry.

Five optional counts in a native record use a shared presence mask, keeping zero
distinct from an absent value. Each thread retains a capacity hint for the last
successful, complete recording of a root at a given level. A matching root can
reserve up to 256 spans and 256 edges within the current detail budget. A changed
graph can grow the vectors normally. The hint contains only an ID, a level and
two sizes; records, labels, identities and timings belong to individual builds.

The [eight-part workload](../benchmarks/bench.py) illustrates a difference
between queue growth and steady state. A capacity of 8,192 starts evicting on
build 135 at 61 slots per build. A fresh process incurs page faults while
growing the queue; earlier allocations can supply already resident pages.
In an 18-round Linux x86-64 control on 2026-12-14 (CPython 3.15.2, GCC 16.2
candidate, 16 logical CPUs), five windows of 30 builds produced 399 median
minor faults before these changes and 203 after them. On this ABI, the
typical span allocation for subsequent deliveries of the same declaration
fell from 64 × 200 to 44 × 160 bytes. Both measurements retain the full trace.

The [Python projection](../src/telemetry/telemetry_sinks.cpp) shares a finite set
of field names and short span IDs within one interpreter. It starts each span or
event with a [shallow dictionary copy](https://docs.python.org/3.15/c-api/dict.html#c.PyDict_Copy)
of immutable defaults, then fills in that record's values. Source paths and operation
names belong to the current projection. Each returned list and dictionary remains
independently editable, including for two spans with identical labels.

For example, the [eight-part document](../benchmarks/bench.py) with full operations
tracing produces 44 spans, one event and 16 dependency edges. Including the build
and metrics dictionaries, the first read materializes 63 dictionaries. This is why
recording, first read and repeated reads are distinct workloads.

Byte fields on composition spans describe logical inputs and outputs. A `parts.join`
span can report a large prefix even when its storage is shared. Summing those fields
measures logical join volume, not memory allocated or bytes physically copied. The terminal
`output.serialize` span includes materializing a deferred output. Token-budget cache hits
refer to the same serialized storage in the current build, including unchanged Markdown
and byte-preserving casts when using the built-in tokenizers.

Tracing levels control span detail: `build` keeps the terminal span, `stages` adds major
stages such as graph resolution and document composition, and `operations` adds node and
callback scopes. Metrics can remain enabled at any level. With content capture enabled, the
final successful output is exported as `content_base64`; it is instead represented by
`content_omitted_bytes` if it exceeds `max_content_bytes`.

## Queues and export

The sink retains native complete-build envelopes in a bounded queue. One build summary
(including its terminal span) consumes one slot; each additional span, event, and dependency
edge consumes another. A build's details are capped by `max_events` and sink capacity. A full
sink evicts its oldest envelopes; the view reports the per-build detail drops and a snapshot of
the sink's cumulative drops. `MemorySink.dropped_events` also includes envelope evictions.

- **Memory** exposes a snapshot immediately. `clear()` drops retained records and resets the
  drop counter.
- **JSONL** appends one complete build envelope per line.
- **SQLite** writes a transactional batch to `builds`, `spans`, `events`, and `metrics` tables.
  The `payload` column on `builds` stores the same envelope as JSONL, including dependency edges.
- **OTLP** sends [OTLP/HTTP JSON](https://opentelemetry.io/docs/specs/otlp/) using the configured
  base HTTP(S) URL and standard `/v1/traces`, `/v1/metrics`, and `/v1/logs` suffixes.
  Build IDs travel as span/log attributes; metrics use trace exemplars to avoid a new metric
  label series per build. Use `headers=` for collector authentication when needed.
  On Linux the exporter accepts `CURL_CA_BUNDLE`, `SSL_CERT_FILE`, and `SSL_CERT_DIR`,
  otherwise it looks for the host's CA bundle instead of assuming the wheel builder's
  trust-store layout. Windows and macOS use the TLS backend's system trust.
  Collector rejections are available through `rejected_records` and diagnostics through
  `last_export_warning`. Acknowledged signals (including partial success) are not replayed.

Persistent sinks perform no I/O during evaluation. Call `telemetry.flush()` to drain all
pending sinks, or `sink.flush()` to drain one sink. Flush releases the GIL while exporting.
An export error is raised independently of the original build result. Unacknowledged records
stay queued after a retryable failure while capacity allows. A remote receiver may accept data
before an acknowledgement is lost, so a retry can still deliver duplicates. Use the same build
and span IDs to correlate them. Use SQLite when different processes write to the same destination.
