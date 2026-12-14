"""First-use and full-delivery controls for the three-build comparison."""

from __future__ import annotations

import hashlib
import json
import random
import statistics
import sys
from collections.abc import Callable, Iterator
from pathlib import Path
from time import perf_counter_ns, process_time_ns
from typing import Any

import bench
import syntwine
from scenarios import ROOT, deliver, fingerprint
from syntwine import Document, Literal, Source, Text

type Row = dict[str, Any]

WARM = 2
MEASURED = 11
TOTAL = WARM + MEASURED


def partitions(parts: list[bytes], separator: bytes) -> list[bytes]:
    size = len(parts)
    return [
        separator.join(parts[i * size // TOTAL : (i + 1) * size // TOTAL])
        for i in range(TOTAL)
    ]


def permutations(
    parts: list[bytes], separator: bytes, rng: random.Random
) -> list[bytes]:
    return [separator.join(rng.sample(parts, len(parts))) for _ in range(TOTAL)]


def corpus(work: Path, seed: int) -> Iterator[tuple[str, list[bytes]]]:
    rng = random.Random(seed)
    goal = (ROOT / "GOAL.md").read_bytes()
    yield "bilingual", permutations(goal.split(b"\n\n"), b"\n\n", rng)

    messages = json.loads((work / "zh-CN.json").read_bytes())["messages"]
    # Each distinct translated string goes into exactly one document.
    values = [value.encode() for value in dict.fromkeys(messages.values())]
    rng.shuffle(values)
    yield "translations", partitions(values, b"\n")

    pages = [p.read_bytes() for p in sorted((work / "book").glob("*.md"))]
    if len(pages) != 112:
        raise ValueError("unexpected manual")
    yield "chapters", partitions(pages, b"\n\n")
    yield "manual", permutations(pages, b"\n\n", rng)


def prepare(work: Path, origin: str, i: int, data: bytes) -> Source[Any]:
    if origin == "str":
        return Text(data.decode())
    if origin == "bytes":
        return Literal(data).as_text()
    path = work / f"stream-{i:02}.md"
    path.write_bytes(data)
    return Source(path).as_md()


def stream(work: Path, origin: str, seed: int) -> dict[str, Row]:
    results: dict[str, Row] = {}
    seen: set[bytes] = set()
    for label, inputs in corpus(work, seed):
        docs = [prepare(work, origin, i, data) for i, data in enumerate(inputs)]
        if any(data in seen for data in inputs) or len(set(inputs)) != TOTAL:
            raise ValueError(f"{label}: repeated input")
        seen.update(inputs)
        samples, cpu, artifacts = [], [], []
        for doc in docs:
            cpu_start = process_time_ns()
            start = perf_counter_ns()
            result = doc.generate(tokenizer="o200k_base")
            data = result.bytes
            tokens = result.usage.tokens
            samples.append(perf_counter_ns() - start)
            cpu.append(process_time_ns() - cpu_start)
            artifacts.append(
                (data, tokens, result.usage.characters, result.usage.bytes)
            )
        outputs = []
        for expected, (data, tokens, chars, size) in zip(
            inputs, artifacts, strict=True
        ):
            if (
                data != expected
                or not tokens
                or chars != len(data.decode())
                or size != len(data)
            ):
                raise ValueError(f"{label}/{origin}: output or usage mismatch")
            outputs.append([hashlib.sha256(data).hexdigest(), size, chars, tokens])
        results[f"{label}-{origin}"] = {
            "ns": statistics.median(samples[WARM:]),
            "warmup_ns": samples[:WARM],
            "samples_ns": samples[WARM:],
            "cpu_ns": statistics.median(cpu[WARM:]),
            "cpu_samples_ns": cpu[WARM:],
            "output": outputs,
        }
    return results


def small() -> dict[str, Row]:
    reference = b"\n\n".join(str(i).encode() for i in range(8))
    plain = bench.make_parts(8)
    template = Document(separator="\n").append(
        *(Text("{n}. {title}").format(n=str(i), title="发布说明 😸") for i in range(8))
    )
    expected = "\n".join(f"{i}. 发布说明 😸" for i in range(8)).encode()
    rows: dict[str, Row] = {}

    def timed(
        name: str, run: Callable[[], Any], output: bytes, batch: int = 300
    ) -> None:
        case = bench.Case(name=name, detail=name, per_sample=batch, run=run)
        samples = bench.run_case(case, repeat=7, warmup=2)
        value = run()
        data = value if isinstance(value, bytes) else value.bytes
        if data != output:
            raise ValueError(name)
        rows[name] = {
            "ns": samples["median_ns"],
            "samples_ns": samples["samples_ns"],
            "output": hashlib.sha256(data).hexdigest(),
        }

    def direct(name: str, doc: Document, output: bytes, field: str) -> None:
        # Time the exact call expression: another Python function call is
        # material when complete generations take hundreds of nanoseconds.
        for _ in range(2):
            if doc.generate().bytes != output:
                raise ValueError(name)
        times = []
        batch = 500
        for _ in range(7):
            start = perf_counter_ns()
            if field == "bytes":
                for _ in range(batch):
                    doc.generate().bytes  # noqa: B018 - include getter and release
            elif field == "usage":
                for _ in range(batch):
                    doc.generate().usage.bytes  # noqa: B018 - include both getters
            else:
                for _ in range(batch):
                    doc.generate()
            times.append((perf_counter_ns() - start) // batch)
        result = doc.generate()
        if result.bytes != output:
            raise ValueError(name)
        rows[name] = {
            "ns": statistics.median(times),
            "samples_ns": times,
            "output": fingerprint(result, result.bytes),
        }

    direct("small-inline", plain, reference, "")
    direct("small-read", plain, reference, "bytes")
    direct("small-usage", plain, reference, "usage")
    timed("small-format", template.generate, expected)
    direct("small-format-read", template, expected, "bytes")
    numbered = Document(separator="\n").append(
        *(Text("{n}. {title}").format(n=i, title="发布说明 😸") for i in range(8))
    )
    direct("small-integer-read", numbered, expected, "bytes")
    entries = [(i + 1, -329 * (i + 1), bool(i % 2), None) for i in range(8)]
    pattern = "{day} / {delta} / {live} {future}"
    mixed = Document(separator="\n").append(
        *(
            Text(pattern).format(day=day, delta=delta, live=live, future=future)
            for day, delta, live, future in entries
        )
    )
    rows_text = "\n".join(
        f"{day} / {delta} / {live} {future}" for day, delta, live, future in entries
    )
    direct("small-mixed-read", mixed, rows_text.encode(), "bytes")
    timed(
        "small-build-read", lambda: bench.make_parts(8).generate().bytes, reference, 60
    )

    # Mutually distinct graphs; no terminal has run on any of them yet.
    docs = [bench.make_parts(8) for _ in range(256)]
    start = perf_counter_ns()
    deliveries = [doc.generate().bytes for doc in docs]
    elapsed = perf_counter_ns() - start
    if any(data != reference for data in deliveries):
        raise ValueError("first delivery")
    rows["small-first-read"] = {
        "ns": elapsed // len(docs),
        "batch_ns": elapsed,
        "count": len(docs),
        "output": fingerprint(plain.generate(), reference),
    }
    return rows


def measure(case: str, work: Path, seed: int) -> dict[str, Row]:
    if case == "small":
        return small()
    if case == "manual-cold":
        path = work / "manual.md"
        doc = Source(path).as_md()
        return {
            case: deliver(
                lambda: doc.generate(tokenizer="o200k_base"), path.read_bytes()
            )
        }
    return stream(work, case.removeprefix("stream-"), seed)


if __name__ == "__main__":
    _, case, workdir, install, seed = sys.argv
    if not Path(syntwine.__file__).resolve().is_relative_to(Path(install).resolve()):
        raise ImportError(syntwine.__file__)
    print(json.dumps(measure(case, Path(workdir), int(seed))))
