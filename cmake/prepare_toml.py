"""Build a private toml++ 3.4.0 header with the released TOML 1.0 layout."""

import sys
from pathlib import Path


def amend(header: str, original: str, *lines: str) -> str:
    if header.count(original) != 1:
        raise ValueError(f"expected a unique toml++ 3.4.0 statement: {original}")
    start = header.index(original)
    indent = header[header.rfind("\n", 0, start) + 1 : start]
    return header.replace(original, ("\n" + indent).join(lines))


def prepare(header: str) -> str:
    # Three buckets contain singleton whitespace characters. Other code
    # points in those buckets (including Greek mu) still reach the switch.
    first = header.index("constexpr bool is_non_ascii_horizontal_whitespace(")
    last = header.index("constexpr bool is_ascii_vertical_whitespace(", first)
    space = amend(
        header[first:last], "default: TOML_UNREACHABLE;", "default: return false;"
    )
    header = header[:first] + space + header[last:]

    # parse_table_header passes arbitrary first characters to parse_key.
    # Its existing error branch handles malformed names such as [@].
    header = amend(
        header,
        "TOML_ASSERT_ASSUME(is_bare_key_character(*cp) || is_string_delimiter(*cp));",
    )

    # https://github.com/marzer/tomlplusplus/pull/276 uses abs(log10).
    # Converting via signed int instead retains the old wrap decisions and
    # therefore the exact bytes charged to downstream budgets.
    header = amend(
        header,
        "val *= -1;",
        "if (val == (std::numeric_limits<int64_t>::min)()) return line_wrap_cols;",
        "val *= -1;",
    )
    return amend(
        header,
        "return weight + static_cast<size_t>(log10(val)) + 1u;",
        "if (std::isnan(val)) return line_wrap_cols;",
        "if (std::isinf(val)) return weight + 1u;",
        "return weight + static_cast<size_t>(static_cast<int>(log10(val))) + 1u;",
    )


def main(source: Path, target: Path) -> None:
    output = prepare(source.read_text(encoding="utf-8")).encode()
    if target.exists() and target.read_bytes() == output:
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(output)


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
