"""Compile one upstream rank file into the portable Syntwine index format."""

import argparse
from base64 import b64decode
from pathlib import Path
from struct import Struct

from token_triples import compile_scalar_pairs, compile_triples

MAGIC = b"SVOCAB02"
HEADER = Struct("<8sIIIIIIII")
WORD = Struct("<Q")
RANK = Struct("<I")
RANK_MASK = (1 << 24) - 1
UINT32_MAX = (1 << 32) - 1
UINT64_MASK = (1 << 64) - 1
MIX = 0x9E3779B97F4A7C15


def hash_token(token: bytes) -> int:
    left = int.from_bytes(token[:8], "little")
    if len(token) <= 8:
        return (left * MIX) & UINT64_MASK
    right = int.from_bytes(token[-8:], "little")
    return ((left ^ ((right << 17) | (right >> 47)) ^ len(token)) * MIX) & UINT64_MASK


def read_ranks(source: Path) -> dict[bytes, int]:
    records: dict[bytes, int] = {}
    ranks: set[int] = set()
    with source.open("rb") as stream:
        for line_number, line in enumerate(stream, 1):
            try:
                encoded, rank_text = line.split()
                token = b64decode(encoded, validate=True)
                rank = int(rank_text)
                if not 0 < len(token) <= 255 or not 0 <= rank < RANK_MASK:
                    raise ValueError("token length or rank is outside the index format")
                if token in records or rank in ranks:
                    raise ValueError("duplicate token or rank")
            except ValueError as error:
                raise ValueError(f"{source}:{line_number}: {error}") from error
            records[token] = rank
            ranks.add(rank)
    if any(bytes([byte]) not in records for byte in range(256)):
        raise ValueError(f"{source}: vocabulary does not contain all 256 single bytes")
    return records


def compile_table(
    entries: list[tuple[bytes, int]], *, inline: bool
) -> tuple[int, int, bytearray, bytearray]:
    """Place low ranks first. Bound unsuccessful probes by the longest displacement."""
    bits = max(1, ((3 * len(entries) + 1) // 2 - 1).bit_length())
    capacity = 1 << bits
    slots = bytearray(capacity * WORD.size)
    payload = bytearray(capacity * RANK.size) if inline else bytearray()
    longest = 0
    for token, rank in entries:
        home = hash_token(token) >> (64 - bits)
        pos = home
        while WORD.unpack_from(slots, pos * WORD.size)[0]:
            pos = (pos + 1) & (capacity - 1)
        longest = max(longest, (pos - home) & (capacity - 1))
        if inline:
            word = int.from_bytes(token, "little")
            RANK.pack_into(payload, pos * RANK.size, rank)
        else:
            word = (len(token) << 56) | (rank << 32) | len(payload)
            payload.extend(token)
        WORD.pack_into(slots, pos * WORD.size, word)
    return capacity, longest, slots, payload


def compile_index(records: dict[bytes, int]) -> bytes:
    pairs = bytearray(b"\xff" * (65536 * RANK.size))
    short: list[tuple[bytes, int]] = []
    long: list[tuple[bytes, int]] = []
    for token, rank in sorted(records.items(), key=lambda item: item[1]):
        if len(token) == 2:
            RANK.pack_into(pairs, int.from_bytes(token, "little") * RANK.size, rank)
        # A nonzero last byte makes a zero-padded word an exact, reversible key.
        table = short if len(token) <= 8 and token[-1] else long
        table.append((token, rank))
    small, near, keys, ranks = compile_table(short, inline=True)
    large, far, descriptors, payload = compile_table(long, inline=False)
    if len(payload) > UINT32_MAX:
        raise ValueError("token byte section exceeds the index format")
    scalar_slots, buckets, scalar_data = compile_scalar_pairs(records)
    # Negative probes dominate intermediate BPE edges. A compact bitmap can
    # rule out absent edges without touching either the keys or their ranks.
    presence = bytearray(small // 2)
    for token, _ in short:
        bit = (hash_token(token) >> 20) & (small * 4 - 1)
        presence[bit >> 3] |= 1 << (bit & 7)
    header = HEADER.pack(
        MAGIC,
        small,
        large,
        max(map(len, records)),
        len(payload),
        near,
        far,
        scalar_slots,
        buckets,
    )
    return b"".join(
        (
            header,
            pairs,
            compile_triples(records),
            scalar_data,
            presence,
            keys,
            ranks,
            descriptors,
            payload,
        )
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="upstream .tiktoken file")
    parser.add_argument("destination", type=Path, help="compiled .bin file")
    args = parser.parse_args()
    blob = compile_index(read_ranks(args.source))
    args.destination.parent.mkdir(parents=True, exist_ok=True)
    args.destination.write_bytes(blob)


if __name__ == "__main__":
    main()
