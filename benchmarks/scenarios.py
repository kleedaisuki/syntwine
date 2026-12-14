"""Worker for compare.py: one installed Syntwine build per fresh interpreter."""

from __future__ import annotations

import hashlib
import json
import random
import sys
from collections import Counter
from collections.abc import Callable
from pathlib import Path
from time import perf_counter_ns
from typing import Any

import bench
import syntwine
from syntwine import (
    JSON,
    Budget,
    BuildOptions,
    Document,
    Generated,
    Literal,
    Source,
    Text,
)

ROOT = Path(__file__).resolve().parents[1]
type Artifact = Generated[Any]
type Row = dict[str, Any]


def fingerprint(result: Artifact, data: bytes) -> Row:
    usage = result.usage
    if usage.bytes != len(data) or usage.characters != len(data.decode()):
        raise ValueError("usage disagrees with the delivered UTF-8 bytes")
    return {
        "sha256": hashlib.sha256(data).hexdigest(),
        "bytes": usage.bytes,
        "characters": usage.characters,
        "tokens": usage.tokens,
        "sources": len(result.sources),
        "source_names": [Path(name).name for name in result.sources],
    }


def peak_kib() -> int | None:
    if not sys.platform.startswith("linux"):
        return None
    status = Path("/proc/self/status").read_text()
    return int(status.split("VmHWM:")[1].split()[0])


def deliver(
    run: Callable[[], Artifact],
    expected: bytes | None = None,
    *,
    unpack_json: bool = False,
) -> Row:
    start = perf_counter_ns()
    result = run()
    data = result.bytes
    value = result.value if unpack_json else None
    elapsed = perf_counter_ns() - start
    peak = peak_kib()
    if expected is not None and data != expected:
        raise ValueError("delivered bytes differ from the reference")
    if unpack_json and value != json.loads(data):
        raise ValueError("Python tree differs from the serialized object")
    return {"ns": elapsed, "peak_kib": peak, "output": fingerprint(result, data)}


def standard(work: Path) -> dict[str, Row]:
    cases = bench.make_cases(work, 1_000, 10_000)
    # Keep the original suite intact. Projecting a large Python tree or even
    # retaining the preceding Generated changes the next parser's heap layout.
    measured = [bench.run_case(case, repeat=5, warmup=2) for case in cases]
    goal = Text((ROOT / "GOAL.md").read_text(encoding="utf-8"))
    cases.append(
        bench.Case(
            name="count-goal",
            per_sample=1,
            detail="Single bilingual GOAL.md, warm o200k_base",
            run=lambda: goal.generate(tokenizer="o200k_base"),
        )
    )
    measured.append(bench.run_case(cases[-1], repeat=5, warmup=2))
    results: dict[str, Row] = {
        row["name"]: {"ns": row["median_ns"], "samples_ns": row["samples_ns"]}
        for row in measured
    }
    for case in cases:
        if output := case_output(case):
            results[case["name"]]["output"] = output
    for case in cases:
        name = case["name"]
        if name in {"count-tokens", "squish-markdown", "telemetry-on", "parse-json"}:
            label = "-value" if name == "parse-json" else "-read"
            results[name + label] = read_result(case, results[name]["output"])
    return results


def case_output(case: bench.Case) -> Row | None:
    result = case["run"]()
    if isinstance(result, Document):
        result = result.generate()
    if isinstance(result, Generated):
        return fingerprint(result, result.bytes)
    return None


def read_result(case: bench.Case, expected: Row) -> Row:
    def consume() -> object:
        artifact = case["run"]()
        assert isinstance(artifact, Generated)
        if case["name"] == "parse-json":
            return artifact.value
        return artifact.trace if case["name"] == "telemetry-on" else artifact.bytes

    raw = bench.run_case({**case, "run": consume}, repeat=5, warmup=2)
    observed = consume()
    if case["name"] == "parse-json":
        result = case["run"]()
        assert isinstance(result, Generated)
        if observed != json.loads(result.bytes):
            raise ValueError(case["name"])
        output = expected
    elif isinstance(observed, bytes):
        if hashlib.sha256(observed).hexdigest() != expected["sha256"]:
            raise ValueError(case["name"])
        output = expected
    elif isinstance(observed, dict):
        output = {
            key: len(observed[key]) for key in ("spans", "events", "dependencies")
        }
    else:
        raise ValueError(case["name"])
    return {"ns": raw["median_ns"], "samples_ns": raw["samples_ns"], "output": output}


def shape(name: str) -> Row:
    # Same 16 KiB block, sizes and layouts as paper/experiments/shapes.py.
    suffix = name.removeprefix("prefix-")
    copies = int(suffix) if suffix.isdecimal() else 256
    raw = (ROOT / "GOAL.md").read_bytes().replace(b"\r\n", b"\n")
    block = raw[:16384].decode(errors="ignore").encode().ljust(16384, b" ")
    leaf = Literal(block)
    graph: Source[bytes] = leaf
    if name == "flat":
        graph = Document("raw").extend([leaf] * copies)
    elif name == "doubling":
        for _ in range(8):
            graph = Document("raw").append(graph, graph)
    else:
        for _ in range(copies - 1):
            graph = Document("raw").append(graph, leaf)
    options = BuildOptions(cache="none" if name == "prefix-uncached" else "session")
    row = deliver(lambda: graph.generate(options=options))
    if row["output"]["sha256"] != hashlib.sha256(block * copies).hexdigest():
        raise ValueError(name)
    return row


def prepend() -> Row:
    labels = [f"{i}: chapter" for i in range(16_384)]
    parts = list(map(Text, labels))

    def run() -> Artifact:
        graph = Document(separator="\n")
        for part in parts:
            graph = graph.prepend(part)
        return graph.generate()

    return deliver(run, "\n".join(reversed(labels)).encode())


def post_stream() -> Row:
    source = (ROOT / "GOAL.md").read_bytes()
    left, right = Literal(b"<"), Literal(b">")

    def run() -> Artifact:
        graph = Document("raw").append(source)
        for _ in range(1536):
            graph = graph.wrap(left, right)
        return graph.generate()

    return deliver(run, b"<" * 1536 + source + b">" * 1536)


def ensure_suffix() -> Row:
    block = (ROOT / "GOAL.md").read_bytes()[:16384].decode(errors="ignore").rstrip()
    leaf = Text(block)
    graph = Document("text").append(leaf)
    for _ in range(160):
        graph = Document("text").append(graph, leaf).ensure_suffix("\n")
    expected = block + ("\n\n" + block + "\n") * 160
    return deliver(graph.generate, expected.encode())


def json_edits(work: Path) -> Row:
    entries = [{"name": f"clause {i}", "value": i} for i in range(4_000)]
    path = work / "entries.json"
    path.write_text(json.dumps(entries), encoding="utf-8")
    graph = Source(path).as_json()
    for i in range(250):
        graph = graph.append_array({"entry": i})
        entries.append({"entry": i})
    return deliver(graph.generate, json.dumps(entries, separators=(",", ":")).encode())


def json_merge() -> Row:
    base = {f"key-{i}": i for i in range(8192)}
    overlay = {f"key-{i}": -i for i in range(4096, 12288)}
    graph = JSON(json.dumps(base)).merge(JSON(json.dumps(overlay)))
    return deliver(
        graph.generate, json.dumps(base | overlay, separators=(",", ":")).encode()
    )


def toml_views(work: Path) -> Row:
    keys = list(range(2_048))
    random.Random(20261213).shuffle(keys)
    path = work / "catalog.toml"
    source = "".join(
        f'[clause_{i}] # Localized policy {i}\ntitle = "第 {i} 条"\nactive = true\nweight = {i % 5}\n'
        for i in keys
    )
    path.write_bytes(source.encode())
    catalog = Source(path).as_toml()
    query = random.Random(20261214).sample(range(len(keys)), 1_024)
    return deliver(
        Document().extend(catalog.table(f"clause_{i}") for i in query).generate
    )


def xml_titles(work: Path) -> Row:
    entries = "".join(
        f'<item id="{i}"><title>{i}</title><key>j{i}</key></item>'
        for i in range(10_000)
    )
    path = work / "entries.xml"
    path.write_bytes(f"<catalog>{entries}</catalog>".encode())
    titles = Source(path).as_xml().xpath("//item").xpath("title").text(",")
    return deliver(titles.generate, ",".join(map(str, range(10_000))).encode())


def rust_book(name: str, work: Path) -> Row:
    paths = sorted((work / "book").glob("*.md"))
    pages = [path.read_bytes() for path in paths]
    data = b"\n\n".join(pages)
    if len(paths) != 112 or len(data) != 1_221_642:
        raise ValueError("unexpected manual")
    if name == "rust-count":
        Text("seed").generate(tokenizer="o200k_base")
        book = Source(work / "manual.md").as_md()
        return deliver(lambda: book.generate(tokenizer="o200k_base"), data)
    if name in {"rust-squish", "rust-squish-parts"}:
        chapters = [Source(path).as_md() for path in paths]
        if name == "rust-squish":
            graph = Document("md").extend(chapters).squish()
        else:
            graph = Document("md").extend(
                Document("md").append(chapter).squish() for chapter in chapters
            )
        return deliver(graph.generate)
    if name == "rust-sections":
        guide = Source(work / "manual.md").as_md()
        occurrences: Counter[str] = Counter()
        queries, expected = [], []
        for heading in guide.sections().generate().value:
            title = heading["title"]
            occurrences[title] += 1
            if heading["level"] >= 2:
                queries.append(guide.section(title, occurrences[title] - 1))
                expected.append(heading["source"])
        if len(queries) != 517:
            raise ValueError("unexpected heading count")
        graph = Document("md").extend(queries)
        return deliver(graph.generate, "\n\n".join(expected).encode())

    if name.startswith("rust-append"):
        # These pinned pages each end in exactly one LF. One page also has
        # a leading LF. MD.append fills in just the missing blank lines.
        data = pages[0] + b"".join(
            p if p.startswith(b"\n") else b"\n" + p for p in pages[1:]
        )
    caps = Budget(bytes=len(data), characters=len(data.decode()))
    target = work / "output.md"

    def publish() -> Artifact:
        parts = [Source(path).as_md() for path in paths]
        if name.startswith("rust-append"):
            book = parts[0]
            if name == "rust-append-bulk":
                book = book.append(*parts[1:])
            else:
                for chapter in parts[1:]:
                    book = book.append(chapter)
            return book.write(target, budget=caps)
        if name == "rust-flat":
            manual = Document("md").extend(parts)
        else:
            manual = Document("md").append(parts[0])
            for part in parts[1:]:
                manual = Document("md").append(manual, part)
        return manual.write(target, budget=caps)

    target.write_bytes(b"old")
    row = deliver(publish, data)
    if target.read_bytes() != data or row["output"]["sources"] != len(paths):
        raise ValueError("incomplete publication")
    return row


def kibana(name: str, work: Path) -> Row:
    catalog = Source(work / "zh-CN.json").as_json()
    if name in {"kibana-parse", "kibana-value"}:
        return deliver(
            catalog.generate,
            (work / "zh-CN.json").read_bytes(),
            unpack_json=name == "kibana-value",
        )
    if name == "kibana-projections":
        strings: dict[str, str] = json.loads((work / "zh-CN.json").read_bytes())[
            "messages"
        ]
        keys = random.Random(3517).sample(list(strings), 8192)
        messages = catalog.get("messages")
        graph = Document().extend(messages.get_text(key) for key in keys)
        return deliver(graph.generate, "\n\n".join(strings[k] for k in keys).encode())
    if name == "kibana-edits":
        messages = catalog.get("messages")
        for i in range(64):
            messages = messages.set(f"site.navigation.{i}", f"Page {i}")
        catalog = catalog.set("messages", messages)
    return deliver(catalog.sort_keys().generate)


def measure(name: str, work: Path) -> dict[str, Row]:
    if name == "standard":
        return standard(work)
    if name in {"flat", "doubling"} or name.startswith("prefix"):
        result = shape(name)
    elif name == "prepend":
        result = prepend()
    elif name == "post-stream":
        result = post_stream()
    elif name == "ensure-suffix":
        result = ensure_suffix()
    elif name == "count-first":
        greeting = Text("Hello, Klee!")
        result = deliver(lambda: greeting.generate(tokenizer="o200k_base"))
    elif name == "json-merge":
        result = json_merge()
    elif name.startswith("rust-"):
        result = rust_book(name, work)
    elif name.startswith("kibana-"):
        result = kibana(name, work)
    else:
        result = {
            "json-edits": json_edits,
            "toml-views": toml_views,
            "xml-titles": xml_titles,
        }[name](work)
    return {name: result}


if __name__ == "__main__":
    _, case_name, scratch, install = sys.argv
    if not Path(syntwine.__file__).resolve().is_relative_to(Path(install).resolve()):
        raise ImportError(f"expected {install}, imported {syntwine.__file__}")
    print(json.dumps(measure(case_name, Path(scratch))))
