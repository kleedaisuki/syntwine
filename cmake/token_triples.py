"""Compile independent UTF-8 scalar merges for token_merge.hpp."""

from __future__ import annotations

import struct
from itertools import pairwise


def space_fold(scalar: bytes, ranks: dict[bytes, int]) -> int:
    """Zero means BPE reaches [space, scalar] before either can join its neighbor."""
    parts = [b" "] + [scalar[i : i + 1] for i in range(len(scalar))]
    while len(parts) > 1:
        if len(parts) == 2 and parts[0] == b" ":
            return 0
        best = 1 << 24
        at = 0
        for i in range(len(parts) - 1):
            rank = ranks.get(parts[i] + parts[i + 1], best)
            if rank < best:
                at, best = i, rank
        if best == 1 << 24:
            break
        parts[at : at + 2] = [parts[at] + parts[at + 1]]
    return len(parts)


def compile_triples(ranks: dict[bytes, int]) -> bytes:
    """Summarize BMP scalar BPE and all possible partial-scalar boundary crossings."""
    table = [0] * 65536
    masks = [0] * 65536
    whole: dict[bytes, int] = {}
    prefixes: dict[bytes, list[int]] = {}
    suffixes: dict[bytes, list[int]] = {}
    for value in range(65536):
        if 0xD800 <= value <= 0xDFFF:
            continue
        scalar = chr(value).encode()
        whole[scalar] = value
        for i in range(1, len(scalar)):
            prefixes.setdefault(scalar[:i], []).append(value)
            suffixes.setdefault(scalar[i:], []).append(value)
        rank = ranks.get(scalar, -1) + 1
        count = 1
        if not rank:
            pair = len(scalar) == 2 or scalar[:2] in ranks or scalar[1:] in ranks
            count = 2 if pair else 3
        table[value] = rank | (count << 24) | (space_fold(scalar, ranks) << 26)

    def mark_neighbors(
        fragment: bytes, bits: int, candidates: dict[bytes, list[int]], *, leading: bool
    ) -> None:
        for width in (1, 2, 3):
            part = fragment[:width] if leading else fragment[-width:]
            if part in whole:
                masks[whole[part]] |= bits
                return
        for other in candidates.get(fragment, ()):
            masks[other] |= bits

    # Only an entry's first boundary can leave the preceding scalar
    # incomplete; only its last can consume a prefix of the next scalar.
    for key in ranks:
        if key.isascii():
            continue
        # A long run can be cut only where no token spans the boundary.
        # Slot 29 across the scalar table doubles as a 65536-bit filter
        # for every complete adjacent pair, even internal to a longer key.
        for left_code, right_code in pairwise(map(ord, key.decode(errors="ignore"))):
            if left_code >= 128 and right_code >= 128:
                table[(left_code * 40503 + right_code) & 0xFFFF] |= 1 << 29
        for width in (1, 2, 3):
            if width >= len(key):
                break
            left, right = key[:width], key[width:]
            if left in whole and right in whole:
                table[whole[left]] |= 1 << 30
                table[whole[right]] |= 1 << 31
            if left in suffixes:
                # The trailing byte fixes the low three bits of each
                # possible preceding scalar, even one cut mid-encoding.
                bits = 256 << (left[-1] & 7)
                mark_neighbors(right, bits, prefixes, leading=True)
            left, right = key[:-width], key[-width:]
            if right in prefixes:
                # The penultimate byte fixes bits 6..8 of the next scalar.
                # A three-byte lead alone leaves all eight options open.
                bits = 255 if width == 1 and right[0] >= 0xE0 else 1 << (right[-1] & 7)
                mark_neighbors(left, bits, suffixes, leading=False)
    return struct.pack("<65536I65536H", *table, *masks)


def _scalar_pairs(ranks: dict[bytes, int]) -> dict[int, int]:
    """Collect two three-byte scalars and the neighboring bytes they can absorb."""
    pairs: dict[bytes, int] = {}
    for key, rank in ranks.items():
        if len(key) == 6 and key[0] >> 4 == 14 and key[3] >> 4 == 14:
            pairs[key] = rank

    # A missing bit rules out every longer entry with this prefix/suffix.
    # Collisions cost a normal vocabulary lookup, never a skipped merge.
    for key in ranks:
        if len(key) <= 6:
            continue
        if key[:6] in pairs:
            pairs[key[:6]] |= 1 << (24 + (key[6] & 3))
        if key[-6:] in pairs:
            pairs[key[-6:]] |= 1 << (28 + (key[-7] & 3))

    result: dict[int, int] = {}
    for key, value in pairs.items():
        try:
            a, b = map(ord, key.decode())
        except UnicodeDecodeError:
            continue
        result[(a << 16) | b] = value
    return result


def _place(
    keys: list[int], slots: list[int], bits: int
) -> tuple[int, list[int]] | None:
    for salt in range(65536):
        ids: list[int] = []
        for key in keys:
            mixed = (key ^ (salt * 0x45D9F3B)) * 0x9E3779B9
            pos = (mixed & 0xFFFFFFFF) >> (32 - bits)
            if slots[pos] or pos in ids:
                break
            ids.append(pos)
        else:
            return salt, ids
    return None


def _pair_slots(pairs: dict[int, int], bits: int) -> bytes | None:
    """Give each bucket a salt selecting distinct unoccupied positions."""
    buckets: list[list[int]] = [[] for _ in range(1 << (bits - 2))]
    for key in pairs:
        bucket = (key * 0x9E3779B9 & 0xFFFFFFFF) >> (34 - bits)
        buckets[bucket].append(key)

    slots = [0] * (1 << bits)
    salts = [0] * len(buckets)
    for i, group in sorted(enumerate(buckets), key=lambda item: -len(item[1])):
        placement = _place(group, slots, bits)
        if placement is None:
            return None
        salts[i], ids = placement
        for pos, key in zip(ids, group, strict=True):
            slots[pos] = (key << 32) | pairs[key]
    return struct.pack(f"<{len(salts)}H{len(slots)}Q", *salts, *slots)


def compile_scalar_pairs(ranks: dict[bytes, int]) -> tuple[int, int, bytes]:
    """One exact lookup per pair: a salt table followed by key/value words."""
    pairs = _scalar_pairs(ranks)
    bits = max(3, (len(pairs) - 1).bit_length())
    while (payload := _pair_slots(pairs, bits)) is None:
        bits += 1
    return 1 << bits, 1 << (bits - 2), payload
