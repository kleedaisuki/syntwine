"""Pair two Syntwine installations on the same interpreter, inputs and CPU."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import random
import statistics
import subprocess
import sys
import tarfile
import urllib.request
import zipfile
from collections import defaultdict
from datetime import UTC, datetime
from pathlib import Path
from tempfile import TemporaryDirectory
from typing import Any

HERE = Path(__file__).resolve().parent
SCRATCH = HERE.parent / ".temp"
BOOK = "c976903459e37407cfa6964530ea3469957b3549"
SEED = 3517
LOCAL = (
    "standard",
    "flat",
    "doubling",
    *(f"prefix-{n}" for n in (8, 16, 32, 64, 128)),
    "prefix",
    "prefix-uncached",
    "prepend",
    "post-stream",
    "ensure-suffix",
    "count-first",
    "json-edits",
    "json-merge",
    "toml-views",
    "xml-titles",
)
PUBLIC = (
    "rust-flat",
    "rust-nested",
    "rust-append",
    "rust-append-bulk",
    "rust-sections",
    "rust-squish",
    "rust-squish-parts",
    "rust-count",
    "kibana-parse",
    "kibana-value",
    "kibana-projections",
    "kibana-sort",
    "kibana-edits",
)
type Row = dict[str, Any]


def fetch(path: Path, url: str, expected: str) -> bytes:
    if path.exists():
        payload = path.read_bytes()
    else:
        with urllib.request.urlopen(url, timeout=90) as response:
            payload = response.read()
    if hashlib.sha256(payload).hexdigest() != expected:
        raise ValueError(f"{path}: unexpected SHA-256 for {url}")
    if not path.exists():
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_bytes(payload)
    return payload


def prepare(work: Path, cases: list[str]) -> None:
    if any(name.startswith("kibana-") for name in cases):
        data = fetch(
            SCRATCH / "benchmarks" / "kibana-zh.json",
            "https://raw.githubusercontent.com/elastic/kibana/v8.10.2/"
            "x-pack/plugins/translations/translations/zh-CN.json",
            "ff4f4c51b8a58ae4620fe435b10d3ca75a1313c2ed1931a8a01da1be52ff1cc9",
        )
        (work / "zh-CN.json").write_bytes(data)
    if any(name.startswith("rust-") for name in cases):
        path = SCRATCH / "formats" / "book.tar.gz"
        fetch(
            path,
            f"https://codeload.github.com/rust-lang/book/tar.gz/{BOOK}",
            "4f385dc23554f78228904047a250e96133d82dd031e09a010fe6c0238aba5b03",
        )
        parts: list[bytes] = []
        (work / "book").mkdir()
        with tarfile.open(path) as book:
            for name in sorted(book.getnames()):
                if name.startswith(f"book-{BOOK}/src/") and name.endswith(".md"):
                    member = book.extractfile(name)
                    if member is None:
                        raise ValueError(name)
                    parts.append(member.read())
                    (work / "book" / f"{len(parts):03d}.md").write_bytes(parts[-1])
        (work / "manual.md").write_bytes(b"\n\n".join(parts))


def identity(install: Path) -> dict[str, str]:
    package = install / "syntwine"
    files = sorted(package.glob("_syntwine_native.*"))
    if not files:
        raise FileNotFoundError(f"expected an installed extension under {package}")
    return {
        path.name: hashlib.sha256(path.read_bytes()).hexdigest()
        for path in [
            *files,
            *sorted(package.glob("*.py")),
            *sorted(package.glob("tokenizer/*.bin")),
        ]
    }


def unpack(source: Path, target: Path) -> Path:
    if source.is_dir():
        return source
    if source.suffix != ".whl":
        raise ValueError(
            f"{source}: expected a Syntwine wheel or installation directory"
        )
    # Syntwine wheels lay out the package and its repaired shared libraries
    # at the archive root. Keep them together on disk for the native loader.
    with zipfile.ZipFile(source) as wheel:
        wheel.extractall(target)
    return target


def worker(install: Path, case: str, work: Path) -> dict[str, Row]:
    env = os.environ | {
        "PYTHONHASHSEED": "0",
        "PYTHONPATH": os.pathsep.join(map(str, (install, HERE))),
    }
    data = subprocess.check_output(
        [sys.executable, "-P", HERE / "scenarios.py", case, work, install],
        env=env,
        cwd=work,
    )
    samples: dict[str, Row] = json.loads(data)
    return samples


def summary(rows: list[Row]) -> Row:
    times = [[pair[v]["ns"] for pair in rows] for v in ("before", "after")]
    ratios = [a / b for a, b in zip(*times, strict=True)]
    result: Row = {
        "before_ns": statistics.median(times[0]),
        "after_ns": statistics.median(times[1]),
        "paired_speedup": statistics.median(ratios),
    }
    if len(ratios) > 1:
        result["speedup_quartiles"] = statistics.quantiles(ratios, method="inclusive")
    if rows[0]["before"].get("peak_kib") is not None:
        for variant in ("before", "after"):
            result[f"{variant}_peak_kib"] = statistics.median(
                pair[variant]["peak_kib"] for pair in rows
            )
    return result


def processor() -> str:
    if sys.platform.startswith("linux"):
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            field, _, value = line.partition(":")
            if field.strip() == "model name":
                return value.strip()
    return platform.processor() or platform.machine()


def compare(
    installs: dict[str, Path], cases: list[str], rounds: int, work: Path
) -> Row:
    rng = random.Random(SEED)
    samples: dict[str, list[Row]] = defaultdict(list)
    outputs: dict[str, Row] = {}
    for r in range(rounds):
        for case in rng.sample(cases, len(cases)):
            order = rng.sample(list(installs), 2)
            runs = {v: worker(installs[v], case, work) for v in order}
            if runs["before"].keys() != runs["after"].keys():
                raise ValueError(f"{case}: different case lists")
            for name in runs["before"]:
                pair: Row = {"first": order[0]}
                for v in order:
                    row = runs[v][name]
                    output = row.pop("output", None)
                    if (
                        output is not None
                        and outputs.setdefault(name, output) != output
                    ):
                        raise ValueError(
                            f"{name}, round {r}, {v}: {output} != {outputs[name]}"
                        )
                    pair[v] = row
                samples[name].append(pair)
        print(f"Completed round {r + 1}/{rounds}", file=sys.stderr, flush=True)
    totals = {name: summary(samples[name]) for name in sorted(samples)}
    return {"summary": totals, "outputs": outputs, "samples": samples}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "before", type=Path, help="baseline wheel or directory containing syntwine/"
    )
    parser.add_argument(
        "after", type=Path, help="candidate wheel or directory containing syntwine/"
    )
    parser.add_argument("--rounds", type=int, default=9)
    parser.add_argument(
        "--cpu", type=int, help="pin the driver and all workers on Linux"
    )
    parser.add_argument("--case", action="append", choices=(*LOCAL, *PUBLIC))
    parser.add_argument(
        "--public", action="store_true", help="include pinned external corpora"
    )
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    cases = args.case or list(LOCAL + (PUBLIC if args.public else ()))
    sources = {"before": args.before.resolve(), "after": args.after.resolve()}
    report: Row = {
        "started_utc": datetime.now(UTC).isoformat(),
        "platform": platform.platform(),
        "python": sys.version,
        "cpu": args.cpu,
        "processor": processor(),
        "inputs": {
            filename: hashlib.sha256((HERE.parent / filename).read_bytes()).hexdigest()
            for filename in (
                "GOAL.md",
                "benchmarks/bench.py",
                "benchmarks/scenarios.py",
                "benchmarks/compare.py",
            )
        },
        "rounds": args.rounds,
        "seed": SEED,
        "cases": cases,
        "wheels": {
            v: {"name": p.name, "sha256": hashlib.sha256(p.read_bytes()).hexdigest()}
            for v, p in sources.items()
            if p.is_file()
        },
    }
    SCRATCH.mkdir(exist_ok=True)
    with TemporaryDirectory(prefix="compare-", dir=SCRATCH) as scratch:
        work = Path(scratch)
        installs = {v: unpack(p, work / v) for v, p in sources.items()}
        report["sha256"] = {v: identity(p) for v, p in installs.items()}
        prepare(work, cases)
        report.update(compare(installs, cases, args.rounds, work))
    report["finished_utc"] = datetime.now(UTC).isoformat()
    args.output.parent.mkdir(exist_ok=True, parents=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{'case':<26} {'before (ms)':>12} {'after (ms)':>12}  paired speedup")
    for name, row in report["summary"].items():
        print(
            f"{name:<26} {row['before_ns'] / 1e6:12.4f} {row['after_ns'] / 1e6:12.4f}"
            f" {row['paired_speedup']:11.2f}x"
        )


if __name__ == "__main__":
    main()
