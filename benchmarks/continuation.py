"""Randomize three installed builds within each original or first-use workload."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import platform
import random
import subprocess
import sys
from collections import defaultdict
from datetime import UTC, datetime
from pathlib import Path
from tempfile import TemporaryDirectory
from typing import Any

import compare

type Row = dict[str, Any]
HERE = Path(__file__).resolve().parent
CONTROLS = ("small", "manual-cold", "stream-str", "stream-bytes", "stream-file")
CASES = (*compare.LOCAL, *compare.PUBLIC, *CONTROLS)
VARIANTS = ("before", "previous", "after")


def identity(path: Path) -> dict[str, str]:
    result = compare.identity(path)
    for lib in sorted((path / "syntwine").glob("_http.*")):
        result[lib.name] = hashlib.sha256(lib.read_bytes()).hexdigest()
    return result


def worker(install: Path, case: str, work: Path, seed: int) -> dict[str, Row]:
    if case not in CONTROLS:
        return compare.worker(install, case, work)
    env = os.environ | {
        "PYTHONHASHSEED": "0",
        "PYTHONPATH": os.pathsep.join(map(str, (install, HERE))),
    }
    data = subprocess.check_output(
        [sys.executable, "-P", HERE / "streams.py", case, work, install, str(seed)],
        env=env,
        cwd=work,
    )
    rows: dict[str, Row] = json.loads(data)
    return rows


def measure(
    installs: dict[str, Path], cases: list[str], rounds: int, work: Path
) -> Row:
    samples: dict[str, list[Row]] = defaultdict(list)
    identities: dict[str, Any] = {}
    rng = random.Random(compare.SEED)
    for i in range(rounds):
        for case in rng.sample(cases, len(cases)):
            order = rng.sample(VARIANTS, len(VARIANTS))
            runs = {v: worker(installs[v], case, work, compare.SEED + i) for v in order}
            names = runs["before"].keys()
            if any(runs[v].keys() != names for v in order):
                raise ValueError(f"{case}: different case lists")
            for name in names:
                outputs = [runs[v][name].pop("output", None) for v in order]
                if any(output != outputs[0] for output in outputs):
                    raise ValueError(f"{name}, round {i}, {order}: {outputs}")
                if (
                    not case.startswith("stream-")
                    and identities.setdefault(name, outputs[0]) != outputs[0]
                ):
                    raise ValueError(f"{name}: output changed in round {i}")
                rows = {v: runs[v][name] for v in VARIANTS}
                samples[name].append({"order": order, "output": outputs[0], **rows})
        print(f"Completed round {i + 1}/{rounds}", file=sys.stderr, flush=True)

    scores = {}
    for name, pairs in sorted(samples.items()):
        previous = [
            {"before": pair["previous"], "after": pair["after"]} for pair in pairs
        ]
        scores[name] = compare.summary(pairs) | {
            "vs_previous": compare.summary(previous),
        }
        if "cpu_ns" in pairs[0]["after"]:
            cpu = [{v: {"ns": pair[v]["cpu_ns"]} for v in VARIANTS} for pair in pairs]
            scores[name]["process_cpu"] = compare.summary(cpu)
    return {"summary": scores, "samples": samples}


def cpus(value: str) -> set[int]:
    result: set[int] = set()
    for entry in value.split(","):
        first, _, last = entry.partition("-")
        result.update(range(int(first), int(last or first) + 1))
    if not result:
        raise ValueError(value)
    return result


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    for label in VARIANTS:
        parser.add_argument(label, type=Path, help="wheel or package installation root")
    parser.add_argument("--rounds", type=int, default=15)
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--cpus", type=cpus, help="Linux CPU list, e.g. 1 or 0-15")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    if args.cpus:
        os.sched_setaffinity(0, args.cpus)
    inputs = {v: getattr(args, v).resolve() for v in VARIANTS}
    cases = list(dict.fromkeys(args.case or CASES))
    metadata: Row = {
        "started_utc": datetime.now(UTC).isoformat(),
        "processor": compare.processor(),
        "system": platform.platform(),
        "python": sys.version,
        "affinity": sorted(os.sched_getaffinity(0))
        if hasattr(os, "sched_getaffinity")
        else None,
        "seed": compare.SEED,
        "rounds": args.rounds,
        "cases": cases,
        "artifacts": {
            v: {
                "name": p.name,
                "sha256": hashlib.sha256(p.read_bytes()).hexdigest()
                if p.is_file()
                else None,
            }
            for v, p in inputs.items()
        },
        "harness": {
            file: hashlib.sha256((HERE / file).read_bytes()).hexdigest()
            for file in (
                "continuation.py",
                "streams.py",
                "compare.py",
                "scenarios.py",
                "bench.py",
                "../GOAL.md",
            )
        },
    }
    compare.SCRATCH.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=compare.SCRATCH) as scratch:
        work = Path(scratch)
        installs = {v: compare.unpack(p, work / v) for v, p in inputs.items()}
        metadata["installed"] = {v: identity(p) for v, p in installs.items()}
        fixtures = list(cases)
        if any(c.startswith("stream-") for c in cases):
            fixtures.extend(["rust-count", "kibana-value"])
        if "manual-cold" in cases:
            fixtures.append("rust-count")
        compare.prepare(work, fixtures)
        report = metadata | measure(installs, cases, args.rounds, work)
    report["finished_utc"] = datetime.now(UTC).isoformat()
    data = (json.dumps(report, indent=2) + "\n").encode()
    args.output.parent.mkdir(exist_ok=True, parents=True)
    if args.output.suffix == ".gz":
        data = gzip.compress(data, mtime=0)
    args.output.write_bytes(data)
    print(
        f"{'case':<26} {'before µs':>12} {'previous µs':>12} {'after µs':>12} {'speedup':>9} {'vs prev':>9}"
    )
    for name, row in report["summary"].items():
        prev = row["vs_previous"]
        print(
            f"{name:<26} {row['before_ns'] / 1000:12.3f} {prev['before_ns'] / 1000:12.3f}"
            f" {row['after_ns'] / 1000:12.3f} {row['paired_speedup']:8.2f}×"
            f" {prev['paired_speedup']:8.2f}×"
        )


if __name__ == "__main__":
    main()
