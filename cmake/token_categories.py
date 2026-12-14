"""Pack the token grammar's character classes from the pinned PCRE2 UCD."""

import re
import sys
from pathlib import Path

# The order groups all letters, then combining marks. Keep the ASCII page first.
TAGS = ("upper", "lower", "dual", "mark", "number", "blank", "line", "other")
CATEGORIES = {
    "Lu": "upper",
    "Lt": "upper",
    "Ll": "lower",
    "Lm": "dual",
    "Lo": "dual",
    "Mc": "mark",
    "Me": "mark",
    "Mn": "mark",
    "Nd": "number",
    "Nl": "number",
    "No": "number",
    "Zs": "blank",
    "Zl": "blank",
    "Zp": "blank",
}
PAGE = 128


def array(source: str, name: str) -> str:
    # PCRE2 provides a one-element placeholder when Unicode support is disabled.
    body = source.rsplit(f"PRIV(ucd_{name})[] = {{", 1)[1].split("};", 1)[0]
    return re.sub(r"/\*.*?\*/", "", body, flags=re.DOTALL)


def tags(path: Path) -> bytes:
    data = (path / "pcre2_ucd.c").read_text(encoding="utf-8")
    properties = (path / "pcre2_ucp.h").read_text(encoding="utf-8")
    if 'PRIV(unicode_version) = "16.0.0"' not in data:
        raise ValueError("review tokenizer classes before changing Unicode version")
    categories = properties[properties.index("ucp_Cc,") :].split("};", 1)[0]
    names = re.findall(r"^\s*ucp_([A-Z][a-z]),", categories, flags=re.MULTILINE)
    if len(names) != 30 or not CATEGORIES.keys() <= set(names):
        raise ValueError("unexpected PCRE2 character category definitions")
    records = [
        TAGS.index(CATEGORIES.get(names[int(index)], "other"))
        for index in re.findall(r"\{\s*\d+,\s*(\d+),", array(data, "records"))
    ]
    blocks = [int(i) for i in re.findall(r"\d+", array(data, "stage1"))]
    indices = [int(i) for i in re.findall(r"\d+", array(data, "stage2"))]
    if len(blocks) * PAGE != 0x110000 or (max(blocks) + 1) * PAGE != len(indices):
        raise ValueError("unexpected PCRE2 Unicode table dimensions")
    pages = bytes(records[index] for index in indices)
    out = bytearray().join(pages[i * PAGE : (i + 1) * PAGE] for i in blocks)
    # Unicode White_Space consists of Z* plus these six control characters.
    for cp in (9, 11, 12, 0x85):
        out[cp] = TAGS.index("blank")
    for cp in (10, 13):
        out[cp] = TAGS.index("line")
    return bytes(out)


def table(name: str, data: list[int]) -> str:
    typ = "std::uint8_t" if max(data) < 256 else "std::uint16_t"
    lines = [
        "    " + ", ".join(map(str, data[i : i + 32])) + ","
        for i in range(0, len(data), 32)
    ]
    return f"constexpr {typ} {name}[] = {{\n" + "\n".join(lines) + "\n};\n"


def main(source: Path, destination: Path) -> None:
    classes = tags(source)
    pages: dict[bytes, int] = {}
    index = [
        pages.setdefault(classes[i : i + PAGE], len(pages))
        for i in range(0, len(classes), PAGE)
    ]
    generated = (
        "// Unicode 16.0.0, derived from PCRE2 (see licenses/pcre2.txt).\n"
        "enum class TokenTag : std::uint8_t { "
        + ", ".join(TAGS)
        + ", end };\n"
        + table("token_pages", index)
        + table("token_tags", list(b"".join(pages)))
    )
    destination.parent.mkdir(exist_ok=True, parents=True)
    destination.write_text(generated, encoding="utf-8")


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
