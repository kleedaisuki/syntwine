"""How the cost of a new, exact count changes with input length."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import random
import statistics
import subprocess
import sys
from collections import defaultdict
from datetime import UTC, datetime
from pathlib import Path
from tempfile import TemporaryDirectory
from time import perf_counter_ns, process_time_ns
from typing import Any

import compare
from continuation import HERE, VARIANTS, cpus, identity

type Row = dict[str, Any]
SIZES = (512, 2048, 8192, 16384, 32768, 65536)
WARM = 2
MEASURED = 5


def cut(data: bytes, rng: random.Random) -> dict[int, list[bytes]]:
    # Distribute source positions across sizes. Advance to the next complete
    # scalar so each byte belongs to just one input, even at a UTF-8 seam.
    order = list(SIZES) * (WARM + MEASURED)
    rng.shuffle(order)
    inputs: dict[int, list[bytes]] = defaultdict(list)
    first = 0
    for size in order:
        end = first + size
        if end > len(data):
            raise ValueError(f"{first} + {size} exceeds {len(data)} bytes")
        while end < len(data) and data[end] & 0xC0 == 0x80:
            end += 1
        inputs[size].append(data[first:end])
        first = end
    if len({raw for rows in inputs.values() for raw in rows}) != len(order):
        raise ValueError("duplicate document")
    return inputs


def samples(work: Path, seed: int) -> dict[str, list[bytes]]:
    rng = random.Random(seed)
    catalog = json.loads((work / "zh-CN.json").read_bytes())["messages"]
    values = list(dict.fromkeys(catalog.values()))
    pages = [p.read_bytes() for p in sorted((work / "book").glob("*.md"))]
    rng.shuffle(values)
    rng.shuffle(pages)
    sources = {
        "translations": "\n".join(values).encode(),
        "book": b"\n\n".join(pages),
    }
    results = {}
    for label, payload in sources.items():
        for size, data in cut(payload, rng).items():
            results[f"{label}-{size}"] = data
    return results


def measure(data: list[bytes]) -> Row:
    from syntwine import Text

    documents = [Text(raw.decode()) for raw in data]
    wall, cpu, observed = [], [], []
    for doc in documents:
        start_cpu = process_time_ns()
        start = perf_counter_ns()
        result = doc.generate(tokenizer="o200k_base")
        payload = result.bytes
        tokens = result.usage.tokens
        wall.append(perf_counter_ns() - start)
        cpu.append(process_time_ns() - start_cpu)
        observed.append((payload, tokens, result.usage.characters, result.usage.bytes))
    checks = []
    for raw, (payload, count, chars, size) in zip(data, observed, strict=True):
        if (
            raw != payload
            or size != len(raw)
            or chars != len(raw.decode())
            or not count
        ):
            raise ValueError("output mismatch")
        checks.append((hashlib.sha256(raw).hexdigest(), size, chars, count))
    return {
        "ns": statistics.median(wall[WARM:]),
        "warmup_ns": wall[:WARM],
        "samples_ns": wall[WARM:],
        "cpu_ns": statistics.median(cpu[WARM:]),
        "cpu_samples_ns": cpu[WARM:],
        "output": checks,
    }


def worker(work: Path, install: Path, seed: int) -> None:
    import syntwine

    if not Path(syntwine.__file__).resolve().is_relative_to(install):
        raise ImportError(syntwine.__file__)
    inputs = samples(work, seed)
    order = sorted(inputs)
    random.Random(seed).shuffle(order)
    print(json.dumps({key: measure(inputs[key]) for key in order}))


def run(work: Path, install: Path, seed: int) -> dict[str, Row]:
    env = os.environ | {
        "PYTHONHASHSEED": "0",
        "PYTHONPATH": os.pathsep.join(map(str, (install, HERE))),
    }
    data = subprocess.check_output(
        [
            sys.executable,
            "-P",
            Path(__file__).resolve(),
            "worker",
            work,
            install,
            str(seed),
        ],
        env=env,
        cwd=work,
    )
    result: dict[str, Row] = json.loads(data)
    return result


def comparison(work: Path, installs: dict[str, Path], rounds: int) -> Row:
    pairs: dict[str, list[Row]] = defaultdict(list)
    rng = random.Random(compare.SEED)
    for i in range(rounds):
        order = rng.sample(VARIANTS, len(VARIANTS))
        runs = {v: run(work, installs[v], compare.SEED + i) for v in order}
        for key in runs["before"]:
            rows = {v: runs[v][key] for v in VARIANTS}
            reference = rows["before"].pop("output")
            for name in ("previous", "after"):
                if rows[name].pop("output") != reference:
                    raise ValueError(f"{key}: round {i}, {name}")
            pairs[key].append({"order": order, "output": reference, **rows})
        print(f"Completed round {i + 1}/{rounds}", flush=True)
    summary = {}
    for key, data in pairs.items():
        prev = [{"before": p["previous"], "after": p["after"]} for p in data]
        summary[key] = compare.summary(data) | {"vs_previous": compare.summary(prev)}
    return {"summary": summary, "samples": pairs}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in VARIANTS:
        parser.add_argument(name, type=Path)
    parser.add_argument("--rounds", type=int, default=15)
    parser.add_argument("--cpus", type=cpus, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    os.sched_setaffinity(0, args.cpus)
    files = {v: getattr(args, v).resolve() for v in VARIANTS}
    compare.SCRATCH.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=compare.SCRATCH) as scratch:
        work = Path(scratch)
        installs = {v: compare.unpack(p, work / v) for v, p in files.items()}
        compare.prepare(work, ["rust-count", "kibana-value"])
        metadata = {
            "started_utc": datetime.now(UTC).isoformat(),
            "affinity": sorted(os.sched_getaffinity(0)),
            "processor": compare.processor(),
            "python": sys.version,
            "rounds": args.rounds,
            "seed": compare.SEED,
            "warmup": WARM,
            "measured": MEASURED,
            "sizes": SIZES,
            "sha256": {
                v: hashlib.sha256(p.read_bytes()).hexdigest() for v, p in files.items()
            },
            "harness": {
                file: hashlib.sha256((HERE / file).read_bytes()).hexdigest()
                for file in ("lengths.py", "compare.py", "continuation.py")
            },
            "installed": {v: identity(p) for v, p in installs.items()},
        }
        report = metadata | comparison(work, installs, args.rounds)
    report["finished_utc"] = datetime.now(UTC).isoformat()
    raw = json.dumps(report, indent=2).encode()
    args.output.parent.mkdir(exist_ok=True, parents=True)
    args.output.write_bytes(
        gzip.compress(raw, mtime=0) if args.output.suffix == ".gz" else raw
    )
    for size in SIZES:
        for label in ("translations", "book"):
            key = f"{label}-{size}"
            row = report["summary"][key]
            print(
                f"{key:<22} {row['before_ns'] / 1000:10.2f} µs → {row['after_ns'] / 1000:10.2f} µs  {row['paired_speedup']:7.2f}×"
            )


if __name__ == "__main__":
    if sys.argv[1:2] == ["worker"]:
        worker(Path(sys.argv[2]), Path(sys.argv[3]), int(sys.argv[4]))
    else:
        main()
