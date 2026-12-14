"""Replay the pair-rectangle experiment independently of Syntwine and tiktoken."""

import base64
import itertools
import random
import sys
from bisect import bisect_left, bisect_right
from collections import defaultdict
from collections.abc import Iterable
from dataclasses import dataclass
from pathlib import Path

BIG = 1 << 25
type Ranks = dict[bytes, int]
type Arc = tuple[int, int, int]


def load(path: Path) -> Ranks:
    ranks: Ranks = {}
    with path.open("rb") as f:
        for line in f:
            word, value = line.split()
            token = base64.b64decode(word, validate=True)
            if not token or token in ranks:
                raise ValueError(f"{path}: invalid vocabulary key")
            ranks[token] = int(value)
    if not all(bytes((i,)) in ranks for i in range(256)):
        raise ValueError(f"{path}: missing byte token")
    return ranks


def encode(text: bytes, ranks: Ranks) -> tuple[bytes, ...]:
    seq = [bytes([b]) for b in text]
    while len(seq) > 1:
        rank, j = min(
            (ranks.get(seq[j] + seq[j + 1], BIG), j) for j in range(len(seq) - 1)
        )
        if rank == BIG:
            break
        seq[j : j + 2] = [seq[j] + seq[j + 1]]
    return tuple(seq)


def parents(ranks: Ranks) -> list[Arc]:
    if not all(0 <= i < BIG for i in ranks.values()):
        raise ValueError("rank outside the experiment's sentinel range")
    if len(set(ranks.values())) != len(ranks):
        raise ValueError("non-unique ranks")
    # Recover the *actual* final split of each ASCII key; arbitrary cuts
    # into known strings do not have the same ordering semantics.
    arcs: list[Arc] = []
    for token, cost in ranks.items():
        if len(token) < 2 or len(token) > 16 or not token.isascii():
            continue
        seq = [bytes([b]) for b in token]
        previous = -1
        while len(seq) > 2:
            rank, j = min(
                (ranks.get(seq[j] + seq[j + 1], BIG), j) for j in range(len(seq) - 1)
            )
            if not previous <= rank < cost:
                raise ValueError((token, cost, seq, previous, rank))
            previous = rank
            seq[j : j + 2] = [seq[j] + seq[j + 1]]
        a, b = seq
        if not (ranks[a] < cost and ranks[b] < cost):
            raise ValueError((token, a, b))
        if max(len(a), len(b)) <= 8:
            arcs.append((cost, ranks[a], ranks[b]))
    return sorted(arcs)


class Forest:
    def __init__(self, arcs: list[Arc], side: int, ranks: Ranks, maximum: int) -> None:
        selected = {
            r for p, r in ranks.items() if p.isascii() and len(p) <= 8 and r < maximum
        }
        graph: dict[int, list[int]] = defaultdict(list)
        for record in arcs:
            if record[0] in selected:
                graph[record[side]].append(record[0])
        self.graph = graph
        self.pos: dict[int, int] = {}
        self.start: dict[int, int] = {}

        def place(i: int) -> None:
            self.start[i] = len(self.pos)
            for child in graph[i]:
                place(child)
            self.pos[i] = len(self.pos)

        for i in range(128):
            token = bytes([i])
            if ranks.get(token, BIG) < maximum:
                place(ranks[token])
        if self.pos.keys() != selected:
            raise ValueError("disconnected merge forest")
        # A competing edit on the left wins a rank tie; one on the right loses it.
        self.strict = side == 2

    def interval(self, r: int, rank: int) -> tuple[int, int]:
        children = self.graph[r]
        j = bisect_right(children, rank) if self.strict else bisect_left(children, rank)
        return (
            self.start[children[j]] if j < len(children) else self.pos[r],
            self.pos[r],
        )


@dataclass
class Atlas:
    coords: dict[int, tuple[int, int]]
    cells: list[int]
    columns: int

    def blocked(self, a: int, b: int) -> bool:
        """Check candidate A | B when A+B is already known to miss the vocabulary."""
        x = self.coords[a][0]
        y = self.coords[b][1]
        return bool(self.cells[x] >> y & 1)


def atlas(arcs: list[Arc], ranks: Ranks, maximum: int) -> Atlas:
    # The left token presents its rightmost path and vice versa.
    x = Forest(arcs, 2, ranks, maximum)
    y = Forest(arcs, 1, ranks, maximum)
    size = len(x.pos)
    changes = bytearray(size + 1)
    changes[0] = 1
    rectangles = []
    for cost, a, b in arcs:
        if a not in x.pos or b not in y.pos:
            continue
        l, r = x.interval(a, cost)
        j, k = y.interval(b, cost)
        if l == r and j == k:
            continue
        rectangles.append((l, r, j, k))
        changes[j] = changes[k] = changes[k + 1] = 1
    # Consecutive columns with no event between them are identical.
    column = list(itertools.accumulate(changes[:-1], initial=-1))[1:]
    events = [0] * (size + 1)
    total = 0
    for l, r, j, k in rectangles:
        j, k = column[j], column[k]
        total += (r - l + 1) * (k - j + 1) - 1
        marked = (1 << (k + 1)) - (1 << j)
        events[l] ^= marked
        events[r + 1] ^= marked
        # Remove the canonical sibling point: the caller already checked
        # whole-key membership. Its removal also excludes the trivial case.
        events[r] ^= 1 << k
        events[r + 1] ^= 1 << k
    active = 0
    actual = 0
    ids: dict[int, int] = {}
    aliases = []
    for mask in events[:-1]:
        active ^= mask
        aliases.append(ids.setdefault(active, len(ids)))
        actual += active.bit_count()
    # Equal areas certify disjointness, so the XOR sweep equals the union.
    if actual != total:
        raise ValueError(("overlapping events", actual, total))
    coords = {r: (aliases[row], column[y.pos[r]]) for r, row in x.pos.items()}
    return Atlas(coords, list(ids), column[-1] + 1)


def verify(
    t: Atlas, ranks: Ranks, pairs: Iterable[tuple[bytes, bytes]]
) -> tuple[int, int]:
    count = good = 0
    for a, b in pairs:
        if a + b in ranks:
            continue
        valid = encode(a + b, ranks) == (a, b)
        if t.blocked(ranks[a], ranks[b]) == valid:
            raise ValueError((a, b, valid, encode(a + b, ranks)))
        good += valid
        count += 1
    return count, good


def synthetic() -> None:
    rng = random.Random(7199)
    count = good = 0
    for _case in range(120):
        ranks = {token: i for i, token in enumerate((b"a", b"b", b"c"))}
        for _step in range(16):
            words = list(ranks)
            for _ in range(64):
                a, b = rng.choices(words, k=2)
                if (
                    len(a + b) <= 8
                    and a + b not in ranks
                    and encode(a + b, ranks) == (a, b)
                ):
                    ranks[a + b] = len(ranks)
                    break
        t = atlas(parents(ranks), ranks, BIG)
        n, g = verify(t, ranks, itertools.product(ranks, ranks))
        count += n
        good += g
    for ranks in [
        {b"a": 0, b"b": 1, b"c": 2, b"abc": 3},
        {b"a": 0, b"b": 1, b"c": 2, b"abc": 3, b"ab": 4},
        {b"a": 0, b"b": 1, b"c": 2, b"ab": 3, b"bc": 3},
    ]:
        try:
            parents(ranks)
        except ValueError:
            continue
        raise ValueError(("unexpected acceptance", ranks))
    print(
        "120 synthetic vocabularies:",
        count,
        "pairs,",
        good,
        "valid; 3 malformed vocabularies rejected",
        flush=True,
    )


def examples() -> None:
    for words in ((b"a", b"aa"), (b"a", b"b", b"c", b"d", b"bc", b"ab", b"cd")):
        ranks = {p: i for i, p in enumerate(words)}
        t = atlas(parents(ranks), ranks, BIG)
        verify(t, ranks, itertools.product(ranks, ranks))
        if len(words) == 2:
            if t.blocked(1, 0) or not t.blocked(0, 1):
                raise ValueError("tie")
        elif not t.blocked(ranks[b"ab"], ranks[b"cd"]):
            raise ValueError("crossing")


def replay(path: Path) -> None:
    ranks = load(path)
    arcs = parents(ranks)
    t = atlas(arcs, ranks, BIG)
    rng = random.Random(274137)
    items = [p for p, rank in ranks.items() if rank in t.coords]
    samples = ((rng.choice(items), rng.choice(items)) for _ in range(60000))
    count, good = verify(t, ranks, samples)
    print(
        path.stem,
        "keys",
        len(t.coords),
        "rows",
        len(t.cells),
        "cols",
        t.columns,
        "tested",
        count,
        "valid",
        good,
        "blocked",
        count - good,
        flush=True,
    )


if __name__ == "__main__":
    examples()
    synthetic()
    inputs = list(map(Path, sys.argv[1:])) or sorted(
        Path("python/syntwine/tokenizer").glob("*.tiktoken")
    )
    if not inputs:
        raise SystemExit(
            "Pass one or more .tiktoken files or run from the project root."
        )
    for p in inputs:
        replay(p)
