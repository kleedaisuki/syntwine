"""Time editing, first delivery and reusing a template with new values."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import random
import subprocess
import sys
from datetime import UTC, datetime
from pathlib import Path
from tempfile import TemporaryDirectory
from time import perf_counter_ns
from typing import Any

import compare
import continuation

HERE = Path(__file__).resolve().parent
MODES = ("full", "reuse", "ready", "dependencies")
HEADINGS = (
    "构建与发布",
    "Documentation",
    "开发工具",
    "Notes de version",
    "数据迁移",
    "Examples",
    "Windows / ARM64",
    "日本語の翻訳",
    "API 兼容性",
    "性能剖析",
    "Unicode 与标点",
    "Release checklist",
)
PATTERN = "{number}. {title} ({tasks})"
BATCH = 128
type Fields = list[tuple[int, str, int]]
type Row = dict[str, Any]


def inputs(seed: int) -> list[Fields]:
    rng = random.Random(seed)
    return [
        [
            (i + 1, title, rng.randint(1, 50))
            for i, title in enumerate(rng.sample(HEADINGS, 8))
        ]
        for _ in range(BATCH)
    ]


def run(mode: str, values: list[Fields], expected: list[bytes]) -> Row:
    from syntwine import Document, Text

    pattern = Text(PATTERN)

    def declare(fields: Fields) -> Document:
        parts = []
        for number, title, tasks in fields:
            template = Text(PATTERN) if mode in {"full", "ready"} else pattern
            name = Text(title) if mode == "dependencies" else title
            parts.append(template.format(number=number, title=name, tasks=tasks))
        return Document(separator="\n").append(*parts)

    # Keep the first-use path free of any prior terminal on a measured graph.
    ready = [declare(row) for row in values] if mode == "ready" else []
    start = perf_counter_ns()
    if ready:
        delivered = [doc.generate().bytes for doc in ready]
    else:
        delivered = [declare(row).generate().bytes for row in values]
    elapsed = perf_counter_ns() - start
    if delivered != expected:
        raise ValueError(f"{mode}: output differs from Python formatting")
    return {
        "ns": elapsed / len(values),
        "batch_ns": elapsed,
        "output": [hashlib.sha256(raw).hexdigest() for raw in delivered],
    }


def worker(install: Path, seed: int) -> None:
    import syntwine

    if not Path(syntwine.__file__).resolve().is_relative_to(install):
        raise ImportError(syntwine.__file__)
    values = inputs(seed)
    expected = [
        "\n".join(f"{n}. {title} ({tasks})" for n, title, tasks in fields).encode()
        for fields in values
    ]
    if len(set(expected)) != BATCH:
        raise ValueError(f"duplicate output at seed {seed}")
    order = random.Random(seed).sample(MODES, len(MODES))
    print(json.dumps({mode: run(mode, values, expected) for mode in order}))


def measure(install: Path, seed: int) -> Row:
    env = os.environ | {
        "PYTHONHASHSEED": "0",
        "PYTHONPATH": os.pathsep.join(map(str, (install, HERE))),
    }
    data = subprocess.check_output(
        [sys.executable, "-P", Path(__file__).resolve(), "worker", install, str(seed)],
        env=env,
        cwd=install,
    )
    result: Row = json.loads(data)
    return result


def compare_batches(installs: dict[str, Path], rounds: int) -> Row:
    rng = random.Random(compare.SEED)
    samples: dict[str, list[Row]] = {k: [] for k in MODES}
    fingerprints = []
    for i in range(rounds):
        order = rng.sample(continuation.VARIANTS, 3)
        runs = {k: measure(installs[k], compare.SEED + i) for k in order}
        expected = runs["before"]["full"]["output"]
        fingerprints.append(expected)
        for mode in MODES:
            rows = {k: runs[k][mode] for k in order}
            for k, row in rows.items():
                if row.pop("output") != expected:
                    raise ValueError(f"{mode}, {k}, round {i}")
            samples[mode].append({"order": order, **rows})
    summary = {}
    for mode, pairs in samples.items():
        prev = [{"before": p["previous"], "after": p["after"]} for p in pairs]
        summary[mode] = compare.summary(pairs) | {"vs_previous": compare.summary(prev)}
    return {"samples": samples, "summary": summary, "outputs": fingerprints}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    for label in continuation.VARIANTS:
        parser.add_argument(label, type=Path)
    parser.add_argument("--rounds", type=int, default=15)
    parser.add_argument("--cpus", type=continuation.cpus, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    os.sched_setaffinity(0, args.cpus)
    wheels = {k: getattr(args, k).resolve() for k in continuation.VARIANTS}
    compare.SCRATCH.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=compare.SCRATCH) as scratch:
        work = Path(scratch)
        installs = {k: compare.unpack(p, work / k) for k, p in wheels.items()}
        report: Row = {
            "started_utc": datetime.now(UTC).isoformat(),
            "rounds": args.rounds,
            "seed": compare.SEED,
            "batch": BATCH,
            "affinity": sorted(os.sched_getaffinity(0)),
            "processor": compare.processor(),
            "python": sys.version,
            "sha256": {
                k: hashlib.sha256(p.read_bytes()).hexdigest() for k, p in wheels.items()
            },
            "harness": {
                file: hashlib.sha256((HERE / file).read_bytes()).hexdigest()
                for file in ("authoring.py", "continuation.py", "compare.py")
            },
            "installed": {k: continuation.identity(p) for k, p in installs.items()},
        }
        report.update(compare_batches(installs, args.rounds))
    report["finished_utc"] = datetime.now(UTC).isoformat()
    raw = (json.dumps(report, indent=2) + "\n").encode()
    args.output.parent.mkdir(exist_ok=True, parents=True)
    args.output.write_bytes(
        gzip.compress(raw, mtime=0) if args.output.suffix == ".gz" else raw
    )
    for key, row in report["summary"].items():
        print(
            f"{key}: {row['after_ns'] / 1000:.2f} µs, {row['paired_speedup']:.2f}× original, {row['vs_previous']['paired_speedup']:.2f}× previous"
        )


if __name__ == "__main__":
    if sys.argv[1:2] == ["worker"]:
        worker(Path(sys.argv[2]), int(sys.argv[3]))
    else:
        main()
