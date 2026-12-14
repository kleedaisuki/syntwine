# Performance baselines

Install the wheel under test, run `python /path/to/syntwine/benchmarks/bench.py`,
and keep its JSON report for comparison on the same Python, CPU, and power
configuration. `--case NAME` can be supplied multiple times to isolate a suspected
regression. `--rows` controls the large inputs and `--parts` the fan-out. Use
`--output .temp/name.json` to keep a local report. Each sample is wall-clock time
per invocation, in nanoseconds; fast workloads are batched to reduce clock
noise. There are no absolute timing assertions.

The startup case launches a new interpreter for each sample. The small assembly
case does not execute the graph; the small generation case reuses a graph but
creates a fresh session per invocation. Large format cases cover file read,
parse, and terminal serialization. Markdown covers the whole-document squish
barrier. Tokenizer warm-up separates vocabulary initialization from steady-state
counting. The fan-out case creates dependencies during evaluation; the callback
case isolates recurring C++ to Python transitions. Telemetry-on and -off use the
same prepared graph and differ only in the native trace and bounded memory sink.

## Three installed builds

[The release-candidate comparison](measurements/2026-12-14-4perf.md)
uses a local rebuild of v0.1.1, the intermediate 3perf build and the final
4perf build for the standard suite, small documents and new-value authoring.
[The preceding full study](measurements/2026-12-14.md) reruns all 49 original
rows and adds 22 controls, comparing the original, 1perf and 3perf builds.
The 30 originally below 50× stay a **fixed cohort**. The other 19 remain
in the report even if they move across the threshold. For comparisons
between releases, use the public wheels as the endpoints.

Use CPython 3.15 and wheels for the same interpreter and platform. From this
checkout, set `PYTHONPATH` for the controller's local benchmark modules.
Each worker imports its selected package from a separate installation root.

```sh
export PYTHONPATH="$PWD/benchmarks"
python -P benchmarks/continuation.py before.whl previous.whl after.whl --case small --rounds 7 --output .temp/small.json
python -P benchmarks/continuation.py before.whl previous.whl after.whl --case standard --case small --cpus 1 --rounds 15 --output .temp/delta.json.gz
python -P benchmarks/continuation.py before.whl previous.whl after.whl --cpus 1 --rounds 15 --output .temp/one.json.gz
python -P benchmarks/continuation.py before.whl previous.whl after.whl --cpus 0-15 --rounds 15 --output .temp/all.json.gz
```

The first command is offline. The other two include the pinned public
corpora below. Choose CPU IDs available on the host. On Linux the driver
and workers inherit the same affinity; a single available CPU selects serial
counting. Include `--case stream-str --case stream-bytes --case stream-file`
to isolate the fresh-input experiment. Each case gets its own interpreter.

- [Small deliveries](streams.py) include a direct method lookup, reading
  bytes, reading usage, substituting string, integer and mixed fields,
  generating 256 separate
  declarations once each, and a complete construction-to-bytes loop.
  The original `generate-small` case still uses a prebound method.
- Each input stream contains two distinct warm-ups and eleven new timed
  documents per corpus. No complete byte string repeats in that stream.
  The translation partition shuffles unique messages and assigns each to a
  single document. The chapter partition uses disjoint sets of book files.
  The other two experiments permute paragraphs or pages; they reuse source
  material. These regimes answer different questions.
- The timer includes `generate(tokenizer="o200k_base")`, `.bytes` and
  `.usage.tokens`. The string variant starts with a newly decoded Python
  string, the byte variant uses `Literal(data).as_text()`, and the file
  variant reads `Source(path).as_md()` during generation. The samples retain
  their bytes; hashing and exact byte, scalar and token checks follow timing.
  The process CPU clock includes worker threads and brackets the wall timer.
- Each stream contributes its median of eleven to one round. The paired
  speedup compares medians for identical seeded inputs within that round.
  Raw samples contain the warm-up times, individual delivery times, process
  CPU samples, output identities and wheel, binary and harness digests.
  The suffix `.gz` selects compressed JSON.

For the intermediate CPU counts in the scaling table, keep the same wheels
and seeds and select the string stream. The first bilingual document is
the first counted input in each fresh worker; its elapsed time is the first
entry of `warmup_ns`. This captures a complete cold request separately from
the eleven calls with a resident vocabulary and any available worker pool.

```sh
for n in 2 4 8; do
    python -P benchmarks/continuation.py before.whl previous.whl after.whl --case stream-str --cpus "0-$((n - 1))" --rounds 15 --output ".temp/scaling-$n.json.gz"
done
```

For CPU cost use [the burst replay](occupancy.py) on a saved comparison.
The driver checks the wheels, benchmark sources and installed binaries
against the saved hashes, reuses the recorded affinity and seeds, and
verifies each document and count. The following example uses the full
16-CPU measurement above. The same command works with the other affinities.

```sh
python -P benchmarks/occupancy.py before.whl after.whl --samples .temp/all.json.gz --output .temp/cpu-all.json.gz
```

In [Linux 6.12](https://github.com/torvalds/linux/blob/v6.12/kernel/sched/cputime.c#L289-L323)
reading the process clock updates the caller immediately; an active helper
on another CPU can be charged at a later scheduler event. A median of
sub-millisecond CPU deltas can thus miss much of the helper work. The
burst replay lets helpers park for 5 ms after warm-up, then records eleven
deliveries as a group. A final 5 ms settling interval charges the helpers'
tail to the CPU clock only. The reported CPU cost is total process CPU
time over all bursts divided by the number of delivered documents. The
response times and speedups still come from the original per-request timers.

To check the stream identities independently, use an environment with the
wheel and `tiktoken==0.14.0` installed. This check is outside the timers.
With the same `PYTHONPATH` as above, run from the project root:

```python
import gzip
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory

import compare
import streams
import tiktoken

run = json.loads(gzip.decompress(Path(".temp/all.json.gz").read_bytes()))
model = tiktoken.get_encoding("o200k_base")
with TemporaryDirectory(dir=compare.SCRATCH) as directory:
    work = Path(directory)
    compare.prepare(work, ["rust-count", "kibana-value"])
    for i in range(run["rounds"]):
        for label, inputs in streams.corpus(work, run["seed"] + i):
            checks = []
            for raw in inputs:
                text = raw.decode()
                count = len(model.encode_ordinary(text))
                checks.append([hashlib.sha256(raw).hexdigest(), len(raw), len(text), count])
            for kind in ("str", "bytes", "file"):
                assert checks == run["samples"][f"{label}-{kind}"][i]["output"]
```

### Authoring with new values

[The authoring experiment](authoring.py) compares the original, intermediate
3perf and newest wheels. Each round fills 128 eight-line release notes with
distinct numbered headings and counts. All four modes deliver identical bytes.
`full` includes creating each template. `reuse` declares the template once
and binds fresh arguments for every line. `ready` builds the filled documents
before timing, then generates each exactly once. `dependencies` makes every
title a direct Text dependency. Each mode retains the bytes for validation.
The per-document time is the batch time divided by 128.

```sh
python -P benchmarks/authoring.py before.whl intermediate.whl after.whl --cpus 1 --rounds 15 --output .temp/authoring.json.gz
```

### Short and long inputs

[The length sweep](lengths.py) separates natural-text input size from
vocabulary and worker startup. It is an additional scaling experiment,
kept separate from the 49 original cases and 22 controls. Using the three
wheel paths and controller environment from above:

```sh
python -P benchmarks/lengths.py before.whl previous.whl after.whl --cpus 1 --rounds 15 --output .temp/sizes-one.json.gz
python -P benchmarks/lengths.py before.whl previous.whl after.whl --cpus 0-15 --rounds 15 --output .temp/sizes-all.json.gz
```

In each round, shuffle unique Chinese messages and shuffle Rust Book
pages. Partition each resulting byte stream in random size order, rounding
each end forward to a UTF-8 scalar boundary. All 84 inputs in the round
are distinct. Each of six sizes per corpus has two warm-up documents and
five timed deliveries. The input is a new Python string and the timer
includes generation, reading bytes and reading the exact Token count.

## Paired release builds

[Measurements and raw data, 2026-12-13](measurements/2026-12-13.md) compare the
same public API at `v0.1.1` and the optimized implementation. The comparison
includes the original runner above and a separate set of end-to-end workloads.

Use CPython 3.15 and two wheels for that interpreter and platform. Each argument
can also be an installation directory containing `syntwine/`. The comparison
stages wheels in separate directories, so it leaves the active environment intact.

```sh
python -P benchmarks/compare.py before.whl after.whl --case prefix --rounds 7 --output .temp/prefix.json
python -P benchmarks/compare.py before.whl after.whl --public --cpu 1 --rounds 15 --output .temp/full.json
```

The first command delivers 4 MiB from a chain of 256 blocks. The second runs
all local workloads plus pinned public corpora. Select an available logical CPU
on Linux, or omit `--cpu` to use the OS scheduler. Repeat `--case` for a subset.
Only the public fixtures require a download on first use; the runner verifies
their SHA-256 digests and keeps them under `.temp/`.

For a source comparison, build both revisions with the same toolchain. For example,
from the optimized tree with the [build prerequisites](../README.md#develop):

```sh
mkdir -p .temp/baseline-src .temp/wheels/before .temp/wheels/after
git archive v0.1.1 | tar -xf - -C .temp/baseline-src
python -m build --wheel --outdir .temp/wheels/before .temp/baseline-src
python -m build --wheel --outdir .temp/wheels/after .
python -P benchmarks/compare.py .temp/wheels/before/*.whl .temp/wheels/after/*.whl --output .temp/local.json
```

Each round randomizes case order, then runs the two builds in randomized order
in fresh processes. `standard` runs the original suite with two warm-ups and five
samples per case; its `-read` and `-value` companions also consume the returned
bytes, trace or Python tree. The other scenarios time one delivery, including
`.bytes`, per process. The comparison checks the delivered content digest,
usage and source names across both builds and every round. The JSON includes
timings in nanoseconds, execution order, output identities, wheel and binary
hashes, and Linux high-water RSS for the single-delivery scenarios.

The speedup is the median of the **within-round** before/after ratios. This can
differ from dividing the two displayed median times. The interquartile range
describes observed variation across pairs. Each row answers a different workload
question; timings of an already flat document, a reparsed source, a cold tokenizer
and a long shared prefix measure different costs.

### Relating the cases to a build

- For a known collection of Parts, `Document().extend(parts)` exercises the flat
  path. A growing document used as an operand of the next one exercises the
  prefix path. Both keep the same public semantics. A callback that consumes
  every intermediate document still needs those bytes at each observation.
- To extract several sections or table views, build the queries from one
  `Source` and assemble the results in one terminal call. A new terminal call
  takes a new input snapshot, including file changes.
- When the application reads a Python JSON tree or a trace dictionary, use
  the corresponding `-value` or `-read` row. When it counts an ordinary manual,
  use `rust-count` rather than the repeated multilingual stress fixture.

## Initial Linux reference (2026-11-21)

Release CMake build with GCC 16.2, CPython 3.15.2, Linux x86-64 QEMU VM.
Median of five samples after one warm-up; fixtures are generated by the runner.
Using prebuilt Text Parts isolates assembly from Part creation.

| Parts | Python loop using `+=` | One `extend()` |
| ---: | ---: | ---: |
| 10,000 | 26.5 ms | 6.0 ms |
| 100,000 | 200.7 ms | 44.1 ms |

This spot check shows no quadratic growth in repeated append. Bulk `extend`
remains preferable when the Parts are already available as an iterable. On the
same VM the eight-Part telemetry case took about 13 µs without tracing and
434 µs with full operation spans and a memory sink. Compare future runs with
the same level, signals, and sink; the tracing cost depends on graph shape.

To reproduce the fan-out check, run the following with `N` equal to `10000` or
`100000`:

```console
python benchmarks/bench.py --case construct-fanout --case extend-fanout --parts N --rows 1 --repeat 5 --warmup 1
```

## Published v0.1.0 Linux wheel (2026-11-21)

The installed `cp315-cp315-manylinux_2_34_x86_64` release wheel was measured
in a Linux x86-64 KVM guest with a QEMU virtual CPU and CPython 3.15.2.
Run `python -P benchmarks/bench.py --repeat 7 --warmup 2` with the default
1,000 Parts and 10,000 rows. These are medians for the runner's synthetic
fixtures, not cross-platform throughput or latency guarantees.

| Workload | Median |
| --- | ---: |
| Launch interpreter and import Syntwine | 71.0 ms |
| Generate an existing eight-Part document | 11.4 µs |
| Assemble 1,000 prebuilt Parts, `+=` / `extend()` | 1.36 / 0.155 ms |
| Generate 1,000 Parts discovered by `bind()` | 2.65 ms |
| Read and squish 970,000 bytes of Markdown | 69.2 ms |
| Count 430,000 bytes with warm `o200k_base` | 45.0 ms |
| Eight-Part document, tracing off / full spans in memory | 10.9 / 333.8 µs |

The first `o200k_base` count of a short string after import took 143.3 ms
median (five fresh interpreters, timing the first `generate()` only).
That initialization is excluded from the warm counting benchmark.

### Where the overhead goes

Follow-up on the same installed wheel and VM, with a warm OS file cache:

- **Process vs. import:** 13 interleaved pairs of fresh subprocesses gave
  29.6 ms for `python -P -c "pass"` and 69.7 ms for
  `python -P -c "import syntwine"`. The median paired difference was
  39.4 ms. In seven separate `-X importtime` runs, the cumulative Syntwine
  import took 33.4 ms, including 8.9 ms for the native extension.
- **Tokenizer initialization:** a standalone GCC 16.2 `-O3` probe of the
  release's tokenizer source timed regex setup, reading the shipped rank
  file, and constructing the in-memory index. In 15 interleaved runs per
  variant, replacing iterator reads with one sized read reduced median read
  time from 19.4 to 4.2 ms and total initialization from 136.3 to 120.1 ms.
  Index construction still took about 115–117 ms. A separate two-pass probe
  (nine runs) split that work into about 33 ms for reservations and text
  decoding and 87 ms for hash table insertion. This is an isolated native
  experiment, not a change to the released wheel.
- **Telemetry:** on the same eight-Part fixture as above, interleaved batches
  of 100 calls gave medians of 12 µs off, 23 µs metrics-only
  (`traces=False, events=False`), 37 µs at `build`, 97 µs at `stages`,
  341 µs at `operations` without a sink, and 349 µs at `operations` with a
  memory sink (12 measured batches after one warm-up). The full trace had
  44 spans, one event, and 16 edges. Its internal duration with the memory
  sink was 44 µs; independently projecting one already-recorded trace via
  `MemorySink.snapshot()` took 260 µs. The internal duration ends before
  sink submission and Python projection and does not include every call
  cost. The independent snapshot confirms that constructing the Python view
  through an intermediate JSON tree accounts for most of the extra latency.

For short-lived processes, rank table construction offers more cold-start
headroom than changing file reads alone. For full tracing, prioritize
on-demand or direct Python projection before optimizing the queue or clocks.

### Bulk text loader experiment

The intermediate text loader read the same shipped rank files in bulk and inserted decoded
keys into a contiguous, open-addressed index instead of allocating one hash
node per key. Each slot stores an offset into shared byte storage, a length,
and a rank. The file format, pretokenization, and BPE rules are unchanged.

Paired Linux test with CPython 3.15.2 and GCC 16.2 `-O3`: link the same
native module objects twice, changing only the tokenizer object; run 13
interleaved fresh Python processes per variant. Time the first
`Text("Hello, Klee!").generate(tokenizer="o200k_base")` after import, then
measure warm counts in the same process.

| Workload | Before | After |
| --- | ---: | ---: |
| First `o200k_base` count, excluding import | 178.2 ms | 84.5 ms |
| Warm count, repository README repeated 64 times | 86.8 ms | 45.9 ms |
| Warm count, 430,000-byte multilingual fixture | 46.3 ms | 38.1 ms |

Counts matched tiktoken 0.14.0 for 6,725 inputs per vocabulary across the
four distinct built-in rank tables (26,900 comparisons).

### Precompiled vocabulary prototype

A Linux-only standalone GCC 16.2 `-O3` experiment moved Base64 decoding and
hash insertion to a packer. The compact binary contains a versioned
little-endian header, 32-bit slots containing rank plus one (zero means an
empty slot), a rank-to-offset array, and the token bytes. Rank gaps, such as
in `p50k_base`, are preserved. The direct layout puts offset, length, and
rank in each slot instead. Both use a specified FNV-1a hash and compare
token bytes on a candidate hit.

Medians of 11 interleaved runs per variant in fresh processes, with a warm
OS file cache. The first count uses the short `Hello, Klee!` input; it
includes regex setup but not interpreter startup or Python import.

| Data and loading | First count | Warm README × 64 | Warm multilingual |
| --- | ---: | ---: | ---: |
| Text ranks, runtime index | 72.28 ms | 26.17 ms | 23.50 ms |
| Compact binary, bulk read | 5.88 ms | 31.57 ms | 22.67 ms |
| Compact binary, read-only mmap | 0.75 ms | 34.86 ms | 25.12 ms |
| Direct binary, bulk read | 8.69 ms | 30.68 ms | 21.36 ms |
| Direct binary, read-only mmap | 0.74 ms | 29.47 ms | 22.37 ms |

The compact mapped prototype agreed with tiktoken 0.14.0 on all 26,900
reference comparisons. Across all four rank tables, deflating each asset
with zlib gave 3.21 MB total for text, 3.64 MB for compact binaries, and
4.95 MB for direct binaries (estimates of the vocabulary payload, not
measurements of a rebuilt wheel).

For production, keep the upstream text as canonical source, generate the
versioned index at build time, and compare the stable hash and lookup layout
against the current warm path before selecting a format. Bulk read captures
most of the cold-start benefit without platform-specific mapping code.

### Packed binary indexes

The implemented format packs the offset, length, and rank in eight bytes per
slot, avoiding the extra offset array of the compact prototype. It uses a
fixed MurmurHash64A and validates the data in one pass, leaving no per-slot
bounds checks on the lookup path. The `o200k_base` index occupies 5.59 MB.

Standalone native comparison on the same Linux VM, using GCC 16.2 `-O3` and
pinning all variants to the same logical CPU. The following are medians of
17 randomly interleaved runs per variant, with the same rank files, text
fixtures and first-count timing as the prototype above.

| Data and loading | First count | Warm README × 64 | Warm multilingual |
| --- | ---: | ---: | ---: |
| Bulk text and runtime flat index | 78.71 ms | 35.31 ms | 27.99 ms |
| Packed index, one bulk read and validation | 9.88 ms | 27.28 ms | 23.91 ms |

Median paired runtime ratios (binary / text) were 0.130, 0.861, and 0.945,
respectively. The bundled binary indexes use about 4.60 MB combined after
deflate, compared with 3.21 MB for the original text payload. These are
native fixture measurements, not timings for interpreter startup.
