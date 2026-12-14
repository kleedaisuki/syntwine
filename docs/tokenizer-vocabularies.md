# Tokenizer vocabulary provenance

The source rank files in `python/syntwine/tokenizer/` are produced by OpenAI and kept unmodified. See the
[upstream encoding descriptors](https://github.com/openai/tiktoken/blob/main/tiktoken_ext/openai_public.py)
and included MIT license. The checksums match those listed by the upstream tokenizer.

| Asset | SHA-256 |
|---|---|
| [cl100k_base](https://openaipublic.blob.core.windows.net/encodings/cl100k_base.tiktoken) | `223921b76ee99bde995b7ff738513eef100fb51d18c93597a113bcffe865b2a7` |
| [o200k_base](https://openaipublic.blob.core.windows.net/encodings/o200k_base.tiktoken) | `446a9538cb6c348e3516120d7c08b09f57c36495e2acfffe59a5bf8b0cfb1a2d` |
| [p50k_base](https://openaipublic.blob.core.windows.net/encodings/p50k_base.tiktoken) | `94b5ca7dff4d00767bc256fdd1b27e5b17361d7b8a5f968547f9f23eb70d2069` |
| [r50k_base](https://openaipublic.blob.core.windows.net/encodings/r50k_base.tiktoken) | `306cd27f03c1a714eca7108e03d66b7dc042abe8c258b44c199a7ed9838dd930` |

## Compiled index

Implementation notes, 2026-12-14 · `SVOCAB02`, tiktoken 0.14.0, Unicode 16.0.0.

[compile_vocabulary.py](../cmake/compile_vocabulary.py) turns each source rank file into
a private, memory-mappable index. Source distributions carry the upstream files; wheels
carry the indexes and the vocabulary license. The [native
reader](../src/platform/tokenizer.cpp) opens each index on first use and maps it
read-only on POSIX and Windows. The mapping owns its storage for the lifetime of the
encoding. Pages can be shared across processes, and a greeting need only fault in the
pages containing its actual keys. A missing file, unsupported header or incorrect
length fails initialization; a subsequent call can retry. The compiler checks unique
tokens and ranks, all single
bytes, and width bounds. The reader checks the version, table dimensions, displacement
bounds and combined file size before deriving pointers. Individual descriptor offsets
are bounded on lookup. This is a private build artifact: change its version with the
layout or hash.

The eight-byte magic `SVOCAB02` precedes eight little-endian 32-bit integers: short
capacity S, long capacity L, longest key, long payload size, maximum short and long
displacements, scalar-pair capacity P and bucket count B. The four capacities are powers
of two. The remaining fields follow in this order:

| Section | Bytes | Contents |
|---|---:|---|
| Initial edges | 4 × 65,536 | Raw ranks of byte pairs; all-one bits mean absent |
| BMP scalars | 4 × 65,536 | Rank plus one and independent merge metadata |
| Partial crossings | 2 × 65,536 | Two directional masks per scalar |
| Scalar pairs | 2B + 8P | Bucket salts, then exact key and rank/flags |
| Short-key filter | S / 2 | Four bits per slot, indexed by hash bits starting at bit 20 |
| Short keys and ranks | 8S + 4S | Zero-padded words, then a separate raw-rank array |
| Long keys | 8L + payload | Packed descriptors, then concatenated key bytes |

A short key has at most eight bytes and a nonzero final byte. Its little-endian word
preserves its exact length as well as its contents. All other keys, including those
ending in NUL, have explicit lengths. A long descriptor holds the offset in its low 32
bits, the rank in the next 24 and the byte length in the high eight. Zero is the empty
slot in both tables. Ranks retain their upstream numbers, including gaps in `p50k_base`.

The hash multiplies a zero-padded short word by `0x9e3779b97f4a7c15` modulo 2⁶⁴. Beyond
eight bytes, the input to this multiplication is the XOR of the first word, the last
word rotated left 17 bits and the byte length. High bits select the first slot. Linear
probing places lower ranks first and stops after the largest displacement actually
needed by the table. The bitmap rejects many unsuccessful intermediate merge probes.
Neither a hash nor a set bit accepts a token: the reader compares the complete key. For
a whole-piece hit the key alone proves that the count is one, keeping the separate rank
array off the hot path.

## Counting the final UTF-8 buffer

A count is over the complete validated output, including the joins between parts. The
grammar is the [ordinary-text pattern for the requested
family](https://github.com/openai/tiktoken/blob/0.14.0/tiktoken_ext/openai_public.py).
Only the encoding data outlives a count. Short inputs use a direct scalar loop; a full
scanner window can amortize the per-range piece and repetition tables.

### Pretokenization

The [three scanners](../src/platform/token_scan.hpp) implement leftmost ordered matches,
not a simultaneous longest match across all alternatives. UTF-8 validation precedes
scanning. All token families share a two-level character classification table generated
by [token_categories.py](../cmake/token_categories.py) from the pinned PCRE2 10.47
Unicode 16.0.0 data. This keeps the Unicode version independent of the Python used to
build the package. Z* and the six additional whitespace controls are recognized
explicitly; only CR and LF are line terminators for the grammar. U+017F is the non-ASCII
casefold of 's' in the two case-insensitive contraction grammars.

In o200k, define `U = Lu|Lt`, `L = Ll` and `D = Lo|Lm|M`. The first word alternative after any
optional prefix is `(U|D)*(L|D)+`. If an L is reached, the maximal initial U/D sequence is
followed by the maximal L/D run. Otherwise greedy backtracking leaves the last D for the
required suffix; the match therefore ends at that D. In the absence of both L and D, the
second alternative consumes the uppercase run. This gives a linear scan with a single
saved dual endpoint, even for long capital strings. A standalone M at the start of a
word is dual; a punctuation cluster that has already won the match can consume M as
non-letter punctuation.

Each 64-byte window starts at a known piece boundary. SSE2, runtime-selected AVX2, or
ARM64 NEON constructs one bit per byte for the base character classes. Each Unicode
scalar is broadcast across its bytes; a continuation mask lets a single punctuation
scalar prefix a word even when it occupies several bytes. Every U+5000..9FFF scalar is a
dual letter in Unicode 16, so its three bytes can be classified from the leading byte in
parallel. The remaining non-ASCII classes use the same table as scalar scanning.

A returned bit denotes a confirmed *start*, never an optimistic end-of-window cut. The
caller consumes only complete pieces between consecutive starts. The initial implicit
start is byte zero; if there is no subsequent confirmed start the scalar scanner
consumes exactly one piece. A prefix of the mask is retained before an apostrophe, an
ambiguous dual-to-upper transition, a slash following a line break in o200k, or a class
requiring scalar decisions. The last open piece is thus scanned with its complete right
context.

A punctuation scalar beginning a fresh run, outside a preceding literal space, can
belong to the following word. The first punctuation in a cluster already owns that
cluster, so its last character cannot prefix a word. The remaining word starts are runs
of letters plus lower-to-upper transitions for o200k. Number runs start at their first
digit, then every third digit for cl100k/o200k. Literal-space attachment in r50k/p50k
applies to letters, numbers and punctuation. In later grammars, a horizontal blank can
prefix a letter, a literal space can prefix punctuation, and numbers stand alone.

For a run mask R and markers A at starts of selected runs, `R & ~(R + A)` marks those runs
in full: unsigned addition carries through the run to its first zero. This removes
punctuation-attached CR/LF before detecting whitespace runs. Every whitespace run starts
a piece, with the final blank before a proven non-whitespace character also starting a
piece unless it is a modern grammar's trailing CR/LF. A horizontal suffix after a free
CR/LF starts a new piece only at the end of the whitespace run. Carry through the suffix
to inspect the terminator; if it is CR/LF or lies beyond the confirmed window, truncate
the batch and leave the decision to scalar matching.

The [Peek2 paper](https://aclanthology.org/2026.acl-srw.10/) motivates direct scanning
for fixed token grammars. Related production work: [tiktoken
5.9.1](https://docs.rs/crate/tiktoken/5.9.1/source/README.md) and
[bitcanon](https://docs.rs/bitcanon/latest/bitcanon/index.html) use bit-parallel
boundary discovery. [Quicktok](https://github.com/dmatth1/quicktok) explores
finite-state pretokenization. Here the exact ordered match and the conservative
mask-prefix rule allow the SIMD and scalar paths to interleave.

### Parallel cuts

The [cut finder](../src/platform/token_parallel.hpp) must prove that a new EOF cannot
change the preceding match. Given two complete adjacent scalars, it rejects every cut
after whitespace. It accepts a following non-CR/LF whitespace scalar, a change into or
out of a number, or a letter followed by CR/LF or a non-apostrophe punctuation/symbol.
Letter here excludes marks. The left match is forced to end and the right match starts
with its original context. An apostrophe can extend a contraction; a mark can extend an
o200k word; CR/LF can be part of a punctuation tail. Merely splitting at newlines would
change the result.

For a direct Python text terminal, the same predicate accepts pairs of Unicode
scalars before UTF-8 conversion. An exact wide Python string of at least 2,048
scalars goes directly to the transcoder when counted: extracting a UTF-8 view
to compile a copy would transcode it once before the counter sees the input.
An earlier counted call can still supply an immutable operand to a later
plain delivery. Workers first measure fixed grains, seeking an independent
cut in the first 64 positions of each grain.
The prefix sum includes **every** grain's byte width, even when its cut is dropped.
For accepted cuts the sum plus the cut's local offset determines the destination
position. Each worker then writes to a disjoint interval of the final allocation
and counts that interval with the serial kernel. Only an exact byte
length match permits this shortcut. In particular, two surrogate code points in a
Python string must not silently turn into a UTF-16 pair. The [transcoder](../src/core/encoding.cpp)
leaves tracing, Python callables and intermediate operations on their ordinary paths.

The two grids below let a running pool help at medium sizes while bounding the
cost of starting workers. Use the larger of the two job counts. The target count
for a grid is the smaller of its per-lane limit times the number of lanes and
the number of full grains in the input. The spacing therefore grows as each
grid fills up, rather than abruptly losing parallelism at a size boundary.

| Input unit | Resident threshold | Cold threshold | Fine grid | Bulk grid |
|:--|--:|--:|:--|:--|
| UTF-8 bytes | 4,096 | 16,384 | 224 bytes, 3 jobs/lane | 768 bytes, 6 jobs/lane |
| Wide Python scalars | 2,048 | 16,384 | 144 scalars, 4 jobs/lane | 384 scalars, 10 jobs/lane |

A 128-byte search after each byte target drops that cut if it cannot prove
one. Long unbroken matches stay intact. A periodicity sample may favor
serial execution; it never contributes a token. The [shared
executor](../include/syntwine/detail/platform/parallel.hpp) uses at most 16 lanes
including the caller. Linux workers follow the caller's affinity mask, and child
processes after fork execute locally. Windows uses the system thread pool and macOS uses
libdispatch. Parallel calls cooperate through the same team, with callers able to drain
their own work. As in [ONNX Runtime's bounded
spinning](https://onnxruntime.ai/docs/performance/tune-performance/threading.html),
short bursts can avoid a kernel wakeup while idle workers sleep.

On Linux x86-64, direct PCRE2 comparison found identical boundaries before and after
5,584,584 accepted cuts across the three families (16-symbol exhaustive five-scalar
strings and 100,000 seeded ten-scalar mixtures). The [native dispatch
tests](../tests/native/test_parallel.cpp) cover concurrent and nested clients, failures,
affinity and process lifetime.

### Reusing work inside one count

The public terminal requests a count after all transforms and serialization.
[Incremental BPE](https://proceedings.mlr.press/v306/jiang26l.html) maintains
the tokenization of every prefix; [streaming BPE](https://pldi26.sigplan.org/details/pldi-2026-papers/87/An-Efficient-Algorithm-for-Streaming-BPE-Tokenization)
studies how much lookahead suffices to finalize tokens. Here the complete
buffer is available. The relevant unit of parallelism is a range whose
**pretokenizer** decisions are independent of later bytes. A bound for the
merge rules alone would leave the preceding whitespace lookahead unresolved.

The counter borrows byte ranges from the final buffer. It memoizes the counts of pieces
requiring merges by exact byte equality. A second, bounded table samples positions in
that same stream to find repeated groups of pieces. Both tables expire with the call.
Neither depends on the application's choice of Document parts; their joins can
[change tokenization](../tests/python/test_token_counts.py).

Suppose `i < j` are actual piece boundaries, and let `C(k)` be the tokens emitted by
this scan up to `k`. The patterns have no lookbehind. Replaying `[i,j)` at `j` therefore
contributes exactly `C(j) - C(i)` if every match in the interval makes the same
decisions at its right edge. The implementation compares the entire interval **plus one
following byte**, and samples only boundaries where that byte settles all remaining
lookahead:

- Before an ASCII digit, any preceding digit run already stopped (e.g. at the
  three-digit limit); other alternatives cannot look through the digit.
- After an ASCII letter or digit and before ASCII whitespace, the preceding
  word, contraction or number is complete.
- After LF, a following non-whitespace character other than slash stops the
  newline and punctuation tails. The test accepts bytes `21`–`7F` except
  `2F` (hex), or a UTF-8 lead byte at least `E4`. All Unicode White_Space scalars
  are at most U+3000. Slash is excluded because o200k permits it after a
  newline in a punctuation tail.

The guard byte remains for the next match; end of input uses ordinary scanning. The hash
only proposes a candidate period. This argument depends on the specific three patterns
and must be revisited alongside any new family.

### Exact merges after a whole-piece miss

[The two-token split experiment](../benchmarks/experiments/rectangles.md)
studies an alternative for short English words. Two vocabulary keys alone
do not certify a split: an earlier merge can cross their boundary. Two
postorder coordinates encode the exposed merge paths, reducing certification
to a point query against forbidden rectangles. On the disjoint chapter stream,
finding a candidate and checking the additional index cost more than ordinary
merging. The experiment retains the counterexamples and a standalone oracle.

The input to [token_merge.hpp](../src/platform/token_merge.hpp) is a complete, validated
UTF-8 regex piece of at least three bytes. The caller has already checked the full key.
Ranks increase with merge priority cost; at equal rank the leftmost pair wins. The
native counter needs only the length of the final sequence. It can stop at two remaining
tokens because reaching one would require the original key. In particular, once a merge
leaves three tokens, the existence of *any* ranked edge proves a final count of two.

Short pieces (up to 128 bytes) keep their frontier on the stack. A 24-bit rank and an
8-bit position reduce the ordered choice to an unsigned minimum. For ordinary 5–16 byte
words a fixed 8- or 16-entry reduction and a cached trailing word avoid dynamic scans
and out-of-bounds loads. Only edges incident to a newly formed token need a new lookup.
For unbounded inputs the fallback uses a tournament tree with left-biased ties, linear
space and O(n log n) total merge work. A long word can therefore take the same short
path in chunks without imposing a maximum input size.

[The vocabulary compiler](../cmake/token_triples.py) records each basic multilingual
plane (BMP) scalar's isolated BPE count, leading-space behavior, and masks for possible
boundary crossings. Consider consecutive scalars U and V. A vocabulary entry crossing
this boundary either contains both in full, starts inside U, ends inside V, or does both
partial cuts. A partial U must be the entry's first scalar fragment; its last byte fixes
U's low three bits. A partial V must be its last fragment; its penultimate byte fixes
bits 6–8 of V, or a lone three-byte lead leaves all eight choices possible. The compiler
enumerates all matching opposite neighbors, including incomplete ones. Thus a missing
bit excludes the corresponding partial crossing; collisions merely cause ordinary
byte-level work.

If neither neighbor can absorb a fragment of a scalar, its internal merges commute with
all neighboring work until it forms a complete token. When its isolated encoding stays
fragmented it is a barrier: keep its extra count and skip its initial edges. For a
leading space the compiler simulates the isolated prefix until it reaches [space,
scalar] or stops. In the first case keep two active units so their edge can compete with
the right neighbor. In the latter case fold the prefix when the right boundary is
protected. These shortcuts rely on the shipped vocabularies' construction: every
multi-byte key can be built by ordered lower-rank merges. This was checked on all
400,790 entries across the four vocabularies.

For two complete three-byte scalars a static perfect hash replaces a general six-byte
string lookup. A bucket salt selects one candidate slot; comparing both scalar values
rejects absent keys exactly. Each rank carries two four-bit extension masks covering
every longer vocabulary key with this pair as prefix or suffix. They can rule out a new
adjacent edge after the pair merges. The salt/slot payload costs 69,632 bytes for o200k,
4,352 for cl100k and 544 for each GPT-2 family index.

Long pieces search a bounded window for a cut between two complete two- or three-byte
scalars of equal width. Bit 29 across the scalar table is a 65,536-bit Bloom filter of
complete non-ASCII scalar pairs anywhere inside vocabulary entries. If that bit and both
partial-crossing tests are clear, no vocabulary key can span the cut. Global BPE then
interleaves independent merge sequences, preserving both local counts. Each resulting
chunk checks its own full key again. A dense region without a proven cut falls back to
the tournament tree. Mixed-width, supplementary-plane and combining sequences retain the
same byte-level semantics. All metadata is vocabulary-derived; the merge routine retains
no document state across calls.

## Verification and isolated measurements

The [Python regression vectors](../tests/python/test_token_counts.py) exercise
aliases, intervening edits, exact budgets, Unicode and concurrent large-document
counts. On 2026-12-14 the end-to-end native path was checked under Clang 22
ASan/UBSan against all 400,790 source ranks and 36,659 valid UTF-8 inputs per
vocabulary (146,636 counts) against tiktoken 0.14.0. Counting independently
after every accepted scalar cut (23,752,864 across all four vocabularies)
gave identical totals. Inputs included the Rust
Book, CommonMark, project sources, generated multilingual text, embedded NUL,
adversarial boundaries, repeated ranges and local edits.

### Scanner

Validation on 2026-12-14 (Linux x86-64, PCRE2 10.47 Unicode 16.0.0, Clang 22.1.8
ASan/UBSan): direct comparison against the original ordered regexes for all three
families covered 1,215,806 inputs and 119,388,175 piece boundaries. Each scalar length
and every emitted batch boundary matched. Inputs included all Unicode scalars in several
surrounding contexts, a 16-symbol exhaustive length-five grammar alphabet, and random
ASCII, multilingual, combining mark, CJK, punctuation and whitespace sequences (seed
437821) at offsets straddling 64-byte windows. An AArch64 Linux cross-build using Clang
22 and QEMU reproduced the x86-64 AVX2 batch-mask digests and 108,319,176 scalar-checked
boundaries on the same saved corpora, omitting the exhaustive alphabet generated inside
the x86 test harness. No native ARM timing is inferred from emulation. The NEON
implementation uses [pairwise weighted
sums](https://developer.arm.com/community/arm-community-blogs/b/servers-and-cloud-computing-blog/posts/porting-x86-vector-bitmask-optimizations-to-arm-neon)
to collect a 64-bit bitmap from four vectors.

Scanner-only medians, Linux x86-64 CPU 8 (AVX2 via runtime dispatch), GCC 16.2.0 -O3
-DNDEBUG, 19 shuffled measurements following two warm-ups (seed 32478); input bytes
resident. The prior path was the ASCII scanner plus PCRE2 fallback. Counting set bits is
the isolated batch-generation cost; iterating each set bit approximates handing pieces
to BPE. Neither measurement includes BPE, UTF-8 validation, file reads or Python
overhead. These are stage timings, not end-to-end token counts.

| o200k input | bytes | pieces | mask coverage | prior | iterate bits | count bits |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GOAL.md | 37,454 | 5,950 | 99.9% | 463 µs | 61.6 µs | 50.5 µs |
| Rust book | 1,221,642 | 274,375 | 99.8% | 8,230 µs | 1,245 µs | 856 µs |
| CommonMark spec | 204,857 | 42,772 | 99.6% | 1,254 µs | 213 µs | 143 µs |

### Merge-only verification (2026-12-14)

The differential run used GCC 16.2.0, C++23, AddressSanitizer and
UndefinedBehaviorSanitizer at -O1, plus tiktoken 0.14.0's single-piece encoder and the
preceding byte-level BPE algorithm as independent oracles. All 1,199,929 pieces
(47,722,550 bytes) agreed across 15 groups per encoding. The groups include fresh names,
source code, multilingual text, vocabulary-derived edge cases, long repeated scalars,
arbitrary BMP and supplementary-plane characters, combining marks, embedded NUL, and
candidate cuts through real vocabulary keys. The long-boundary generator (seed 81653)
placed every complete non-ASCII BMP pair observed in a vocabulary entry at offsets 108,
216 or 324, with repeated neighbors and mixed-width padding.

The independent-cut experiment used a single pinned logical CPU (9), GCC 16.2.0 -O3,
median of five shuffled trials measured with thread CPU time, o200k, and identical ranks
for the two variants. Each corpus used 90 pre-segmented continuous runs of 45–5,555
scalars drawn with seed 813. For the CJK groups, the source text was stripped to its
three-byte BMP characters to stress very long words; Arabic used two-byte characters.
The 108-byte search endpoint gave the following results compared with a direct
tournament fallback above 128 bytes:

| Continuous runs | Input bytes | Tournament | Independent cuts |
|---|---:|---:|---:|
| Project prose (GOAL.md) | 65,913 | 7.74 ms | 1.32 ms |
| Kibana Chinese strings | 65,913 | 7.87 ms | 1.23 ms |
| Random Han | 65,913 | 3.36 ms | 0.43 ms |
| Arabic | 43,942 | 2.40 ms | 0.97 ms |
| ASCII names | 21,971 | 1.37 ms | 1.38 ms |

These timings isolate BPE on vocabulary misses. Whole-piece hits, regex scanning,
validation, file I/O, and scheduling belong to the end-to-end benchmark.

### Input-locality and scheduling experiments

The distinction between repeated *pieces* and repeated *documents* matters.
Engines such as [tokensim](https://github.com/SudoEvrything/tokensim)
exploit frequent short pieces. We measured both local and shared merge tables
within a single count on 2026-12-14 (Linux x86-64 KVM, GCC 16.2, AVX2).
The shared prototype used 2,048 atomic slots containing a source offset,
piece length and token count. A hit required full equality with the source
slice after acquiring the slot. On CPUs 6–15, 15 shuffled rounds of 13
calls per corpus, two warm-ups discarded, the chapter median was 99.8 µs
with local tables and 98.7 µs shared. The corresponding whole-book times
were 1,077 and 1,072 µs. A 100,000-byte random alphanumeric and Base64
punctuation mixture (seed 631) moved from 262 to 334 µs. These are native
counts only. Per-range tables keep writes local and expire with each range.

The wide-string pipeline comparison included fresh Python strings, result
bytes and token usage. On CPUs 0–15, 13 paired rounds (seeds 78291–78303),
parallelizing the byte-width pass reduced the median for disjoint groups
of Rust Book pages from 238 to 134 µs and the shuffled whole manual from
1,995 to 1,313 µs. Both variants used the same scanner and merge kernel.
The [installed-wheel results](../benchmarks/measurements/2026-12-14.md)
measure the complete build and report the two CPU affinities independently.
