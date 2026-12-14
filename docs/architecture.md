# Native execution and distribution

## State and evaluation

A Source is a handle to a shared, immutable native graph node. A compound expression owns its
operands; it never holds a reference to the session that evaluates it. The session owns context,
node visitation, memoized values, and per-build diagnostics. Encountering a new Source through
a callback adds an edge to the *current* session and visits the dependency before resuming the
caller. This follows the suspending scheduler described in
[Build Systems à la Carte](https://simon.peytonjones.org/assets/pdfs/build-systems-jfp.pdf);
unlike a build cache, the memo table is deliberately not reused across input snapshots.

Purity propagates through dependencies actually visited. A pure expression downstream of an
impure node is not memoized, including when the impure dependency is discovered dynamically.
Evaluation enforces the configured node and depth limits as well as thread stack headroom,
using the platform stack range and [CPython's native recursion guard](https://docs.python.org/3.15/c-api/exceptions.html#recursion-control).
On Windows the effective evaluation depth is also capped at 256 to leave room for native
exception unwinding; a lower user-configured limit takes precedence.
The [last-owner drain](../include/syntwine/detail/core/drain.hpp) releases chains of graph
nodes, operations and deferred byte joins iteratively. A long Post Stream can be much deeper
than the evaluation stack.

The [session's record log](../src/core/core.cpp) scans its first eight distinct IDs directly.
Larger builds add a linear-probing index. Growth seals the current page and indexes its
records by address. A suspended parent can therefore keep a reference to its own record
while `bind` appends an arbitrary number of dependencies. The Part count is a bounded
allocation hint, not a limit: a large list may also repeat just one expression.

A Document separates its ordered Parts from its Post Stream. Structural methods edit only the
Parts; previously declared post operations are applied to the new complete composition.
[Parts](../include/syntwine/detail/core/document_parts.hpp) use a height-balanced
[concatenation tree](https://dblp.org/rec/conf/lcpc/ProkopecO15.html) with up to 32 entries
per leaf and a partial leaf at either end. Bulk extension packs leaves in declaration order.
Subtree sizes guide positional edits and slices; only the affected paths change. Earlier
versions retain the other subtrees. Each map, filter or post operation adds one link to its
stream. The evaluator reads the chosen version in declaration order, allocating an array of
operation pointers once per stream. Inspection and telemetry enumerate declared edges on demand.

### Compiling closed declarations

At the first eligible terminal call, [lowering](../src/core/program.cpp) can express a
closed declaration as a sequence of copies from immutable operands. This is a small instance
of [partial evaluation](https://lafo.ssw.uni-linz.ac.at/pub/papers/2012_SPLASH_Truffle.pdf):
the shape of the graph is fixed, while the destination belongs to the new invocation.
The [program](../include/syntwine/detail/core/program.hpp) borrows spans from the original
strings and literals. Formatting with plain strings or direct Text fields selects those
operands. Exact signed 64-bit integers can supply decimal immediates with stable
addresses; Boolean and None fields have fixed spellings. Larger Python integers use
the current interpreter's digit limit and subclasses retain their formatting hooks.
A worklist expands nested raw, text and Markdown documents without following
the graph on the C++ stack. Trimming adjusts the bounds of as many spans as it crosses.
Prefix and suffix tests compare the requested end across spans before inserting an edge.
The declaration owns neither a joined result nor an evaluation session. Every execution
writes a fresh contiguous result.

The program carries a bound on visits and depth plus exact byte and scalar sizes. Traces,
dynamic operations, custom formatting, unresolved constraints and error paths use the
general evaluator. A formatting argument matters even if its field is absent: evaluating it
can observe context or run user code. The [binding](../include/syntwine/detail/bindings/dispatch.hpp)
specializes exact receiver types only. It delegates other calls to the original pybind11
descriptors before making any user-defined conversion. If a call has a known signature
but needs the full interpreter, the decoded arguments go directly to that interpreter.
By-value results can reside in one Python allocation. A live Usage view keeps its own
result alive, never its source graph. The view's type is bound once by the descriptor.
A source has a different identity contract. Exact Text, Literal and Document instances
keep their ordinary unique owner and [pybind11 identity registration](https://github.com/pybind/pybind11/blob/v3.1.0/include/pybind11/detail/class.h).
They can address that holder directly because the native wrappers have a single known
layout. Python subclasses still use the ordinary initialization path.

An immutable format argument or direct Text reference can be captured directly from
the call's argument array. The [format binding](../src/formats/text.cpp) retains both
the positional and keyword containers, including unused values, and records direct
dependencies in call order. A small local table of ASCII field names saves repeated
Python string creation during lowering. Numeric names, including Unicode decimal
digits, still select positional arguments. The ordinary formatter handles larger
tables, user-defined conversions, format specifications and mutable arguments.

Two frequent lookups, `Document.generate` and `Generated.bytes`, can call the original
descriptor directly on the exact native type. The guard checks a positive CPython type
version. [CPython invalidates dependent versions when a base changes](https://github.com/python/cpython/blob/3.15/Objects/typeobject.c#L1098-L1155).
Subclass lookups, replacement methods and changed properties preserve Python's normal
dispatch. A saved bound method continues to point to its original function. See the
[descriptor and lifetime journeys](../tests/python/test_build_reuse.py).

The [copy scheduler](../include/syntwine/detail/platform/pages.hpp) distinguishes a
resident destination from a new allocation. On Linux a
[residency sample](https://man7.org/linux/man-pages/man2/mincore.2.html) on the middle
page can trigger [batched write faults](https://man7.org/linux/man-pages/man2/madvise.2.html)
for complete interior pages of a 512 KiB to 2 MiB allocation. At and above 2 MiB,
an already-running pool can fill a resident destination in parallel. Prefix offsets
partition **output bytes**, so one very large operand can occupy more than one worker.
The ordinary sequential copy handles fresh large allocations and cold worker pools.
All paths write the same Python-owned bytes before publication.

## Byte ownership and materialization

The tree above stores **declarations**. It is separate from the [byte representation](../src/core/buffer.cpp)
constructed by a session. A filtered Part can disappear, a callback can select new dependencies,
and separators are evaluated only for two or more surviving Parts.
Converting a Document into another Source introduces a dependency on its final bytes, not on its
pre-join fragments. For example, embedding generated Markdown into TOML passes the finished
bytes through the TOML UTF-8 string boundary before serialization.

Following the [rope](https://research.google/pubs/ropes-an-alternative-to-strings/) approach,
a large join retains an ordered list of immutable inputs, a separator and a checked byte length.
Joins of at most 1 KiB coalesce into one chunk to bound the cost of retaining tiny operands.
Concatenation, wrapping and Markdown block edits can share earlier results. Prefix and suffix
operations walk from the requested end, including across nested separators. Byte length is
known even when a small graph describes an output larger than memory.

Consumers that need contiguous bytes (including Python callbacks, structural parsers and
byte replacements) materialize their own root. An iterative traversal copies a repeated
subtree from its first completed range in the destination. For a terminal byte or text join,
it fills a [CPython bytes writer](https://docs.python.org/3.15/c-api/bytes.html#pybyteswriter)
directly during generation. The same bytes back the terminal checks, write, content capture
and Python result. A byte cap that already fails on logical length can reject the join before
allocating this output. Only a session owns deferred joins; a value that escapes into Python
owns contiguous storage. Flat buffers can share a cached UTF-8 fact across threads.

An immutable Python input or one of its slices can back a native byte view. Slices retain
the contiguous root rather than a chain of intermediate windows. A view has a length; its
end need not be NUL-terminated. While packing many large operands the copier sums their
scalar counts, reverting to a scan of the final allocation when a code point crosses a
seam. For tiny operands one contiguous SIMD scan is cheaper.

CPython callbacks consume already evaluated values. Native operations release the GIL where
they only work on native data and do not manipulate Python reference counts. A fresh terminal
call is not a way to resolve dependencies inside a callback: use `bind` or `defer` and return the
Source instead. Single-argument callbacks use
[`PyObject_CallOneArg`](https://docs.python.org/3.15/c-api/call.html#c.PyObject_CallOneArg).
A captured operation snapshots its argument containers and records dependency edges in
one traversal. Each invocation resolves fresh containers in the same argument order.
The [package facade](../python/syntwine/__init__.py) registers the native extension and
its vocabulary directory at import. [Explicit lazy imports](https://peps.python.org/pep-0810/)
defer the Python typing and telemetry facades until they are used. The public aliases,
including star imports, still refer to the original objects.

## Markdown and XML representations

Markdown keeps its original UTF-8 buffer. Structural queries use
[CommonMark block parsing](https://spec.commonmark.org/0.31.2/#appendix-a-a-parsing-strategy)
on first use and edit original source
ranges rather than rendering the tree. In particular, heading-looking lines inside fences or
indented code are not edits. Whole-document Markdown squish only collapses blank gaps between
independent top-level blocks; it does not rewrite intra-block whitespace or gaps containing
unrepresented constructs such as link definitions. A conservative scan looks for three
line endings separated only by spaces or tabs, treating CRLF as one ending. Absent such
a gap the original bytes already meet the policy. On SSE2, the prefilter can
also nominate gaps containing control bytes; only a subsequent check of the
original source can admit an edit. The [range scanner](../src/formats/markdown.cpp)
feeds cmark windows at block resets, retaining possible cross-gap openers and every open
container. Heading queries need title inlines, while squishing needs only the block boundaries.
Reference-link budget consumption triggers a full parse in source order. Link queries always
use a complete tree. The first section lookup indexes titles, occurrences and source ranges
for that immutable tree. Markdown block append and prepend require only the two line
endings nearest either side of the seam.

The [XML reader](../include/syntwine/detail/formats/xml_reader.hpp) checks a subset of XML 1.0
with plain text, attributes and unqualified names. It validates nesting, uniqueness of attribute
names, character validity and document boundaries before accepting the source. Other documents
and structural queries use [libxml2](https://gnome.pages.gitlab.gnome.org/libxml2/), with external
entity loading disabled. Whole-tree output preserves references to external entities; a detached
fragment that still depends on their declarations is a serialization error. The value keeps
the parsed tree and the original payload. The parser stores short text in the
node itself via [`XML_PARSE_COMPACT`](https://gnome.pages.gitlab.gnome.org/libxml2/html/parser_8h.html).
XPath selects an
ordered view over that same tree; a multi-context query deduplicates results and uses
[libxml2's node-set sort](https://github.com/GNOME/libxml2/blob/v2.15.4/xpath.c#L2552)
for document order. Edits copy only the active forest and never mutate the input.
Unmodified values preserve the original byte encoding. Structural edits serialize as UTF-8,
and extracted fragments carry namespace declarations needed to stand alone. Passing Text
or bytes to an XML constructor creates text nodes; only explicit XML operands insert markup.
Markup-only squish never treats inferred indentation as disposable text: absent a declared
element-only content model, whitespace between elements is preserved. The explicit
`element_only` policy also removes indentation from elements with no mixed text, while
respecting `xml:space`.

## JSON and TOML representations

JSON retains its original validated bytes. For arrays of flat records the
[record index](../include/syntwine/detail/formats/json_records.hpp) uses one complete object
to identify key and punctuation runs separated by scalar fields, as in
[Mison's use of recurring structure](https://www.microsoft.com/en-us/research/wp-content/uploads/2017/05/mison-vldb17.pdf).
It verifies every literal and field. After confirming a fixed layout the
[byte scanner](../include/syntwine/detail/formats/byte_run.hpp) compares four rows at
once with 16-byte vectors or runtime-dispatched AVX2. The index represents consecutive
matches with a starting row, count and stride. It records individual spans elsewhere.
The [projection](../src/formats/json_reader.cpp) can reuse column widths from the
preceding checked row only inside that run: two objects of equal total size can
have different field boundaries. A miss returns to the first unchecked row.
[Index and changing-width examples](../tests/python/test_json_edits.py) cover random
access on both sides of these transitions. Otherwise, for inputs of at least 256 bytes the
[reader](../src/formats/json_reader.cpp) asks [yyjson](https://github.com/ibireme/yyjson/blob/0.13.0/doc/API.md)
for a strict, complete parse into a compact sequence of values. This representation is
sometimes called a *tape*. Numeric lexemes stay raw for conversion by the same numeric
rules as [jsoncons](https://github.com/danielaparker/jsoncons). Small documents, nesting
beyond the tape reader's 64 levels and all reader failures go through the original parser,
which remains authoritative for diagnostics. Object-field projections can read the
tape directly: they retain the original owner and index wide objects by decoded key.
Both the record index and the tape can project directly into fresh Python containers.
The tape can reuse decoded keys within a projection, checking the complete key; it skips
shadowed values before converting numbers and containers.
Other structural consumers materialize the ordered jsoncons tree on demand; an operation
needing its own mutable copy can decode directly into that copy. Thus the
[on-demand approach](https://arxiv.org/abs/2312.17149)
here defers **conversion**, not validation. JSONPath queries run natively. Minifying
unmodified source strips only JSON whitespace outside string literals, retaining number
spellings, escapes, and member order.

Above [jsoncons's small-object filter](https://github.com/danielaparker/jsoncons/blob/v1.10.0/include/jsoncons/ordered_json_object.hpp#L365-L399),
an index over decoded keys detects duplicates in input order. The first value wins.
Repeated lookups on a materialized wide object build a similar index after enough linear scans.
A projected JSON value aliases the lifetime of its parent tree. Successive local edits
record changes on a shared predecessor chain: input dependencies, key types and array bounds
are resolved at their original steps, while copying the tree waits until a consumer needs
it. Replacing a key preserves its slot; deleting and then setting it appends a new slot.

For flat TOML catalogs a [section index](../include/syntwine/detail/formats/toml_catalog.hpp)
validates declarations, scalar syntax and uniqueness. Single-table views can use their
original byte ranges. Other inputs, full typed projections and general edits use the
[toml++](https://marzer.github.io/tomlplusplus/) tree.
A table view shares the root and carries a key path, so subtable edits can still return
the complete document via `root()`. A lazy layout index belongs to the parsed snapshot.
It maps [preorder subtree intervals](https://docs.basex.org/12/Node_Storage) back to source
order, including sections interleaved with unrelated tables. Edits use parser-reported key and value ranges to
splice the original text, mapping character columns to byte offsets. The result is
reparsed and compared with the edited tree before publication. Canonical serialization
is the fallback for changes that cannot preserve the original layout; source comments
remain available even in that fallback. Passing a binary Source to a TOML value position
means strict UTF-8 decoding to a TOML string, not inserting TOML syntax.

The JSON and TOML readers share a [fixed-width run matcher](../include/syntwine/detail/formats/byte_run.hpp)
on SSE2 and AArch64 NEON. Each lane begins as a literal from a verified row. The grammar may
widen a digit to `0..9` (or `1..9` in the leading position of a multi-digit integer) and
select safe string bytes. After twelve successful single-row probes the matcher can
check four records per pass, emitting a separate range for each. Every row must match,
including punctuation. A width change,
escape or mismatch resumes parsing at the same row. The inferred layout belongs to that
one input; no schema or validation result carries over to another file read.

Line wrapping affects the bytes seen by downstream budgets. The build uses a private
copy of the pinned TOML 1.0 header with a narrow [width correction](../cmake/prepare_toml.py).
The original estimator cast negative base-10 exponents directly to an unsigned size.
[Upstream #276](https://github.com/marzer/tomlplusplus/pull/276) uses the absolute value
instead, changing the wrapping of ordinary fractions. We convert the exponent to a signed
integer first and explicitly handle infinities, NaN and the minimum signed integer.
This keeps the [published layout boundaries](../tests/python/test_toml_views.py).
The same build header lets a malformed table name reach the parser's existing
key diagnostic instead of assuming that its first character is valid. A non-whitespace
character sharing a lookup bucket with a space remains an ordinary character.
The TOML version, depth limit, diagnostics and numeric spelling remain intact.

Reinterpretation always goes through serialized bytes. Explicit `to_json()` and
`to_toml()` instead convert the native trees; TOML dates and times become ISO strings
in JSON, and values with no target representation (e.g. JSON null in TOML) fail.

## Exact final-output budgets

The UTF-8 validator counts Unicode scalar values, rejects overlong encodings and surrogates,
and operates on the actual serialized bytes. Binary content can have byte usage without
character or token usage. A Document Post Stream can change both UTF-8 validity and token
boundaries; no budget accumulates estimates from individual Parts.
For flat inputs the validator uses scalar decoding below 32 bytes and
[simdutf](https://github.com/simdutf/simdutf/releases/tag/v9.5.1) above that cutoff,
combining validation with counting. See [Keiser and Lemire](https://arxiv.org/abs/2010.03090)
for the vectorized approach. An unflattened join combines **exact** scalar summaries
in postorder. On a cut through a scalar, at most three leading continuation bytes and
one unfinished tail need to cross an edge. Their concatenation must decode to one scalar.
This handles binary Parts and separators that become valid only together.

At a direct Python Text terminal, the [native transcoder](../src/core/encoding.cpp)
can use [PEP 393](https://peps.python.org/pep-0393/) code points before allocating a
UTF-8 copy. It locates certified token boundaries, computes exact output offsets and
uses [vectorized transcoding](https://r-libre.teluq.ca/2400/3/Transcoding%20Billions%20of%20Unicode%20Characters%20per%20Second%20with%20SIMD%20Instructions.pdf)
to fill the final bytes. A worker counts its own validated range. Even a pair of adjacent
surrogates in a Python string is an encoding error, not a UTF-16 pair. Only the immutable
literal's encoding can stay with the declaration; token counts always belong to the call.

The built-in tokenizers implement ordinary-text byte pair encoding (BPE) with the
[upstream tiktoken patterns and rank tables](https://github.com/openai/tiktoken/blob/main/tiktoken_ext/openai_public.py).
[Precompiled vocabulary indexes](tokenizer-vocabularies.md#compiled-index) ship in the wheel
and are loaded only for the named encoding; terminal calls do not download data.
The build derives Unicode 16 character classes from pinned PCRE2 data for a native scanner;
the wheel needs no regular-expression engine. Whitespace follows that version's
`White_Space` property.
Strings resembling control tokens are counted as ordinary input text. Values for
`gpt2`/`r50k_base`, `p50k_base`/`p50k_edit`, and `o200k_base`/`o200k_harmony` share
rank tables because their differences are in control tokens under these semantics.

For short pieces a stack array packs rank and position; longer pieces use a tournament tree
over an indexed linked list. Merging invalidates only adjacent candidates. Repeated pieces
and groups of pieces may reuse work within **one count**, on the final serialized bytes
and subject to the [pretokenizer's boundary rules](tokenizer-vocabularies.md).
Custom tokenizers retain their observable serialization and callback boundaries.
The formal distinction between a ranked merge algorithm and a longest-match tokenizer is
discussed in [Formalizing BPE Tokenization](https://arxiv.org/abs/2309.08715).

## File output and distributions

The [reader](../src/platform/reader.cpp) opens each source when evaluation reaches it. The
descriptor's size is a reservation hint: it fills a private bytes writer up to EOF with the
GIL released. On Linux, workers can [read disjoint ranges](https://man7.org/linux/man-pages/man2/pread.2.html)
of a large regular file and validate UTF-8 interiors together. The caller checks split code
points before publishing a count. Short reads or changed metadata trigger an ordered retry on
the same descriptor. Keeping just one input open also avoids a latency cliff seen when opening
112 chapters together: [Linux 6.12](https://github.com/torvalds/linux/blob/v6.12/fs/file.c#L151-L163)
can wait for an RCU grace period to expand a descriptor table shared by multiple threads.

The writer creates an exclusive sibling temporary file, writes and closes it, then performs a
same-filesystem rename (POSIX) or replacement (Windows). A failed build never opens the output
path. A failed write removes its temporary file. This is atomic publication, not a promise of
crash durability across power loss.

The CMake build pins dependency sources by SHA-256. The wheel contains the CPython core, a
private HTTP transport, vocabulary data, third-party notices, and typing metadata. Constructing
an OTLP sink resolves the native HTTP factory; ordinary builds load neither curl nor its TLS
backend. The sink can still export and retry with the GIL released. The Linux wheel uses
manylinux 2.34 and wheel repair for non-system runtime libraries (including OpenSSL 3).
Windows uses Schannel for
OTLP HTTPS instead of shipping a parallel system trust store. macOS uses the SDK's HTTP client.
Only the standard CPython 3.15 ABI is built by the current release matrix. GitHub Actions
builds the wheels from the sdist and runs native checks and Python integration tests against
the installed wheels on Linux, Windows, and macOS.
