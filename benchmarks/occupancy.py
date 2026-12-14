"""Replay a measured stream in bursts to charge worker CPU across scheduler ticks."""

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
from datetime import UTC, datetime
from pathlib import Path
from tempfile import TemporaryDirectory
from time import perf_counter_ns, process_time_ns, sleep
from typing import Any

import compare
import continuation

type Row = dict[str, Any]
HERE = Path(__file__).resolve().parent
SETTLE = 0.005


def load(path: Path) -> Row:
    data = path.read_bytes()
    obj: Row = json.loads(gzip.decompress(data) if path.suffix == ".gz" else data)
    return obj


def burst(
    work: Path, origin: str, inputs: list[bytes], expected: list[list[int | str]]
) -> Row:
    import streams

    documents = [
        streams.prepare(work, origin, i, data) for i, data in enumerate(inputs)
    ]
    observed = []
    for doc in documents[: streams.WARM]:
        warm = doc.generate(tokenizer="o200k_base")
        observed.append((warm.bytes, warm.usage.tokens, warm.usage.characters))
    timed = documents[streams.WARM :]
    # Linux process CPU clocks may defer charges on other running cores
    # until a scheduler event. Let the helpers park on both sides. The
    # second drain charges the tail to this burst, outside elapsed time.
    sleep(SETTLE)
    cpu_start = process_time_ns()
    start = perf_counter_ns()
    for doc in timed:
        result = doc.generate(tokenizer="o200k_base")
        observed.append((result.bytes, result.usage.tokens, result.usage.characters))
    elapsed = perf_counter_ns() - start
    sleep(SETTLE)
    cpu = process_time_ns() - cpu_start
    for index, (raw, (data, tokens, chars), identity) in enumerate(
        zip(inputs, observed, expected, strict=True)
    ):
        check = [hashlib.sha256(data).hexdigest(), len(data), chars, tokens]
        if raw != data or check != identity:
            raise ValueError(f"{origin}, input {index}: {check} != {identity}")
    return {"deliveries": len(timed), "elapsed_ns": elapsed, "cpu_ns": cpu}


def worker(work: Path, install: Path, samples: Path, origin: str) -> None:
    import streams
    import syntwine

    if not Path(syntwine.__file__).resolve().is_relative_to(install):
        raise ImportError(syntwine.__file__)
    source = load(samples)
    observations: dict[str, list[Row]] = {}
    for i in range(source["rounds"]):
        for label, inputs in streams.corpus(work, source["seed"] + i):
            name = f"{label}-{origin}"
            expected = source["samples"][name][i]["output"]
            values = burst(work, origin, inputs, expected)
            observations.setdefault(name, []).append(values)
    print(json.dumps(observations))


def measure(
    work: Path, install: Path, source: Path, origin: str
) -> dict[str, list[Row]]:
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
            source,
            origin,
        ],
        cwd=work,
        env=env,
    )
    rows: dict[str, list[Row]] = json.loads(data)
    return rows


def summary(rows: list[Row]) -> Row:
    count = sum(x["deliveries"] for x in rows)
    times = [x["elapsed_ns"] / x["deliveries"] for x in rows]
    return {
        "deliveries": count,
        "elapsed_ns": sum(x["elapsed_ns"] for x in rows) / count,
        "cpu_ns": sum(x["cpu_ns"] for x in rows) / count,
        "median_burst_ns_per_doc": statistics.median(times),
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--samples", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    path = args.samples.resolve()
    source = load(path)
    os.sched_setaffinity(0, source["affinity"])
    if sorted(os.sched_getaffinity(0)) != source["affinity"]:
        raise ValueError("the measured CPU set is unavailable")
    for file, digest in source["harness"].items():
        if hashlib.sha256((HERE / file).read_bytes()).hexdigest() != digest:
            raise ValueError(f"source differs: {file}")
    files = {"before": args.before.resolve(), "after": args.after.resolve()}
    for variant, wheel in files.items():
        if (
            hashlib.sha256(wheel.read_bytes()).hexdigest()
            != source["artifacts"][variant]["sha256"]
        ):
            raise ValueError(f"{wheel} differs from measured wheel")
    origins = [
        case.removeprefix("stream-")
        for case in source["cases"]
        if case.startswith("stream-")
    ]
    if not origins:
        raise ValueError("a stream measurement is required")
    report: Row = {
        "started_utc": datetime.now(UTC).isoformat(),
        "input_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        "driver_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        "affinity": source["affinity"],
        "processor": compare.processor(),
        "python": sys.version,
        "settle_seconds": SETTLE,
        "samples": {},
        "summary": {},
        "order": {},
    }
    rng = random.Random(source["seed"])
    compare.SCRATCH.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=compare.SCRATCH) as scratch:
        work = Path(scratch)
        installs = {k: compare.unpack(p, work / k) for k, p in files.items()}
        for variant, install in installs.items():
            if continuation.identity(install) != source["installed"][variant]:
                raise ValueError(f"{variant} installation differs")
        compare.prepare(work, ["rust-count", "kibana-value"])
        for origin in rng.sample(origins, len(origins)):
            order = rng.sample(list(files), len(files))
            report["order"][origin] = order
            for variant in order:
                print(origin, variant, flush=True)
                groups = measure(work, installs[variant], path, origin)
                for key, rows in groups.items():
                    report["samples"].setdefault(key, {})[variant] = rows
                    report["summary"].setdefault(key, {})[variant] = summary(rows)
    report["finished_utc"] = datetime.now(UTC).isoformat()
    output = (json.dumps(report, indent=2) + "\n").encode()
    args.output.parent.mkdir(exist_ok=True, parents=True)
    args.output.write_bytes(
        gzip.compress(output, mtime=0) if args.output.suffix == ".gz" else output
    )


if __name__ == "__main__":
    if sys.argv[1:2] == ["worker"]:
        worker(Path(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4]), sys.argv[5])
    else:
        main()
