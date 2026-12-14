# Recognizing a two-token BPE split with two ordered forests

2026-12-14 · Syntwine 0.1.1, 3perf kernel · research result, not a runtime dependency

**Decision.** Keep the existing merge kernel. The rectangle index answers an
exact question about a *proposed* split. Discovering that split and fetching
the proof cost more on fresh English chapters than running the short merger.

## What the index decides

Take a complete pretokenizer piece `S` that missed whole-token lookup. Pick
`S = A || B`, where both sides are exact vocabulary keys. Is the ordinary
byte-pair encoding of S **exactly** [A, B]? A positive answer certifies count
two. A negative answer rejects only this split. The regular-expression
boundaries remain the responsibility of the pretokenizer.

Two known strings alone are insufficient. Give priority to `bc`, then `ab`,
then `cd`, with all single bytes available. The split `ab|cd` exists but
`abcd` encodes as `a, bc, d`. Four bytes are minimal for a count
counterexample: with three, a proposed two-key split supplies a ranked pair,
and the whole-key miss prevents a second merge. For identity, three bytes
suffice: with the single merge `aa`, the result for `aaa` is `aa|a`, not
`a|aa`. That tie explains the two different inequalities below.

Related work: [GitHub's pair validation](https://github.com/github/rust-gems/blob/main/crates/bpe/src/byte_pair_encoding.rs)
and [Hayase et al., ICML 2026](https://proceedings.mlr.press/v306/hayase26a.html)
use the exposed boundary trajectory. Here we materialize the trajectory
conflicts as rectangles, which permits a separate study of space versus
query cost.

## Construction and argument

Assume unique ranks, smaller first, leftmost equal occurrence first. Recover
each key's **actual last merge** by greedy bytewise replay, not an arbitrary
split into two vocabulary strings. Require nondecreasing replay priorities
and each parent strictly later than its two children. Every token used in a
query must be constructible. The experiment checks all ASCII keys of at most
16 bytes; endpoints are ASCII keys of at most eight bytes. No crossing of
these endpoints can use a longer key. For an endpoint rank cap, retain all
eligible crossing rules **including those above the cap**. If the required
construction fails, discard the index and use ordinary merging. The replay
script raises at construction so such inputs stay visible.

Build forest X by linking each token to its **right** child; build Y by
linking it to its **left** child. Single bytes are roots. In each forest,
visit a node's children in increasing rank and number nodes in postorder.
The rightmost trajectory of A is the path from its final byte to A in X.
The leftmost trajectory of B is the corresponding path in Y.

Consider a rule of rank z with canonical split `q | r`. On the isolated
trajectories, q and r would be formed before z. They can still be adjacent
when this rule wins precisely in the following Cartesian product:

| Axis | Allowed endpoints |
|---|---|
| X | q itself, plus subtrees of children of q with rank **> z** |
| Y | r itself, plus subtrees of children of r with rank **≥ z** |

The next left-internal merge absorbing q wins a tie with the crossing.
The next right-internal merge absorbing r loses a tie. Each allowed set
is a contiguous suffix of a postorder subtree, hence an interval.

Until the first crossing, the global execution interleaves the two isolated
executions: every earlier merge inside either endpoint remains available
with its original order. At the first crossing the merged substring's
internal steps are exactly its own greedy construction, since all its
previous steps were internal. Its last split is therefore canonical and the
point lies in the displayed rectangle. Conversely, if the point lies in a
rectangle, either an earlier crossing has already invalidated the split or
this rule crosses before either exposed token is absorbed internally. The
union thus represents the invalid splits. The one corner (q,r) can be
removed because its concatenation is itself a vocabulary key.

The implementation sweeps rows with XOR start and stop events. It checks
that the resulting set-bit area equals the sum of input areas, after
coordinate compression and corner removal. Any overlap would strictly
reduce that area. This is an executable precondition for using XOR instead
of a general union. Consecutive columns with no intervening event coincide;
equal rows can then be interned.

## Independent reproduction

Run `python3.15 -P benchmarks/experiments/rectangles.py` from the project
root, or pass explicit `.tiktoken` paths to the [standard-library script](rectangles.py).
The oracle runs greedy merges directly from bytes. For each file it samples
60,000 ordered pairs with seed 274137 and excludes whole-key hits. Seed
7199 generates 120 small vocabularies; exhaustive ordered pairs produced
41,033 eligible checks. Both minimal examples above and three malformed
vocabularies are included.

| Vocabulary | Eligible endpoints | Distinct rows | Column runs | Pairs checked | Blocked |
|---|---:|---:|---:|---:|---:|
| o200k_base | 105,592 | 32,596 | 25,699 | 59,998 | 2,922 |
| cl100k_base | 75,010 | 23,495 | 19,355 | 59,996 | 2,344 |
| p50k_base | 38,502 | 12,548 | 9,140 | 59,999 | 2,381 |
| r50k_base | 38,495 | 12,544 | 9,127 | 59,999 | 2,382 |

All 239,992 sampled pairs and all eligible synthetic pairs agreed. These
are vocabulary-pair checks, not end-to-end speed measurements.

## Cost on real text

The pinned 112-page Rust Book, joined by two line feeds, contains 13,411
ASCII whole-key misses of 5–16 bytes under o200k. Of these, 12,002 have
count two. Exhaustive eligible splits with endpoint ranks below 65,536
certified 9,554. The full rank-indexed prototype used 4,907,288 extra bytes;
collapsing identical column runs reduced that to 2,005,060 with the same
256-bit block deduplication. Replacing the rank lookup with a direct-mapped
65,536-slot endpoint locator increased that to 2,529,348 bytes. A collision
in the latter only defers to the ordinary merger.

Linux x86-64 KVM, GCC 16.2.0 Release, CPython 3.15.2. Each process ran the
project's `benchmarks/streams.py stream-str`: two warm-ups and eleven new
chapter documents with disjoint pages, timing generation, bytes and exact
usage. Seeds start at 62955; process order is shuffled with seed 741619.
Each group used the same frozen objects except the tokenizer. Times are
medians of process medians, ratios are medians of within-round ratios;
the runs in the two groups are separate.

| Candidate | CPUs | Rounds | Baseline → candidate | Speedup [middle 50%] |
|---|---|---:|---:|---:|
| Rank-indexed, all eligible splits | 6 | 13 | 751.68 → 908.84 µs | 0.766× [0.720, 0.909] |
| Rank-indexed, all eligible splits | 4–7 | 15 | 291.64 → 362.92 µs | 0.779× [0.725, 0.835] |
| Direct locator, compressed columns | 6 | 11 | 694.42 → 747.14 µs | 0.902× [0.864, 1.002] |
| Direct locator, compressed columns | 4–7 | 13 | 279.87 → 305.19 µs | 0.952× [0.883, 1.029] |

All three native variants checked with Clang 22 ASan/UBSan matched 199,998
o200k ranks and 36,659 ordinary-text references each. The timing result
applies to candidate discovery on this workload; the rectangle predicate
and its independent replay above operate on already known token pairs.

[Raw experimental measurements](../measurements/2026-12-14-rectangles.json.gz)
contain records by index family and CPU allocation. The `base` entry in
each round is the 3perf algorithm rebuilt with the same GCC 16.2.0 toolchain.
