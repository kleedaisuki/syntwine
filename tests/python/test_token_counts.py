"""Whole-output token admission across native scanner and merge boundaries."""

from concurrent.futures import ThreadPoolExecutor

from _support import WorkspaceTest
from syntwine import (
    Budget,
    BudgetExceeded,
    Document,
    EncodingError,
    Literal,
    Source,
    Text,
)

# Ordinary counts from tiktoken 0.14.0, in vocabulary order. Alias encodings
# share these ranks and treat special-looking content as ordinary text.
FAMILIES = (
    ("o200k_base", "o200k_harmony"),
    ("cl100k_base",),
    ("p50k_base", "p50k_edit"),
    ("r50k_base", "gpt2"),
)
BLOCK = "Group 1234: 你好，世界。🌷 Café a\u0301_\0 \r\n\r\n"


def stripe(i: int) -> str:
    return (
        f"{i:04d} /{i * i} ___can't 'ſ{chr(0x4E00 + i)}Æ中Đạ⽣\u0301 \0\0 "
        + "東" * (i % 23)
        + (".\r\n/", "\u2007\u3000\r\n ", "\u0301\v\f  '\t", " \r\\|\n👩🏽\u200d💻")[
            i % 4
        ]
    )


class TokenCounts(WorkspaceTest):
    def test_medium_text_changes_delivery_without_changing_token_boundaries(
        self,
    ) -> None:
        body = "".join(map(stripe, range(512)))
        # A scalar cut can lie on the other side of a byte threshold. Run
        # a long request first to exercise both the resident and serial paths.
        Text(body).generate(tokenizer="o200k_base")
        for size, counts in (
            (2047, (1512, 2146, 2413, 2414)),
            (2048, (1513, 2147, 2414, 2415)),
            (4096, (3040, 4311, 4841, 4842)),
            (8191, (6074, 8659, 9686, 9688)),
            (16383, (12094, 17236, 19294, 19298)),
            (16384, (12095, 17238, 19296, 19300)),
        ):
            raw = body[:size].encode()
            for family, count in zip(FAMILIES, counts, strict=True):
                name = family[0]
                text = Text(raw.decode())
                first = text.generate(tokenizer=name)
                self.assertEqual(first.usage.tokens, count)
                self.assertEqual(first.usage.characters, size)
                self.assertEqual(first.bytes, raw)
                plain = text.generate()
                self.assertEqual(plain.bytes, raw)
                self.assertIsNone(plain.usage.tokens)
                self.assertEqual(text.generate(tokenizer=name).usage.tokens, count)
                direct = Literal(raw).as_text().generate(tokenizer=name)
                self.assertEqual(direct.usage.tokens, count)

    def test_fresh_text_and_utf8_bytes_agree(self) -> None:
        # Exercise all three internal Unicode widths before Python has cached
        # a UTF-8 representation of the input.
        for word, counts in (
            ("façade ß å", (8393, 9592, 13237, 13237)),
            ("你好。Ωα\u0301", (10791, 13189, 18033, 18033)),
            ("𠀀𰻞 👩🏽\u200d💻", (21582, 23980, 27625, 27625)),
        ):
            raw = "".join(f"{i:05} {word}\r\n" for i in range(1199)).encode()
            for family, count in zip(FAMILIES, counts, strict=True):
                for source in (Text(raw.decode()), Literal(raw).as_text()):
                    result = source.generate(tokenizer=family[0])
                    self.assertEqual(result.usage.tokens, count)
                    self.assertEqual(result.usage.characters, len(raw.decode()))
                    self.assertEqual(result.bytes, raw)

    def test_unicode_error_precedes_token_admission(self) -> None:
        # Adjacent Python surrogate code points must not become a UTF-16 pair.
        for surrogate in ("\ud800", "\ud800\udf00"):
            text = "語句 " * 5000 + surrogate + "hello " * 900
            with self.assertRaises(EncodingError):
                Text(text).generate(tokenizer="unknown", budget=Budget(tokens=1))

    def test_independent_counts_across_parallel_boundaries(self) -> None:
        # Every line changes. Surround potential cuts with combining marks,
        # whitespace, digit grouping, contractions and partial UTF-8 tokens.
        text = "".join(map(stripe, range(631)))
        jobs = [
            (value, name, count)
            for value, counts in (
                (text, (23712, 33688, 38039, 38046)),
                (text[::-1], (26861, 36213, 39601, 39759)),
            )
            for family, count in zip(FAMILIES, counts, strict=True)
            for name in family
        ]

        def verify(job: tuple[str, str, int]) -> None:
            value, name, count = job
            result = Text(value).generate(tokenizer=name, budget=Budget(tokens=count))
            self.assertEqual(result.usage.tokens, count, name)
            self.assertEqual(result.bytes, value.encode())

        with ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(verify, jobs))

    def test_scanner_and_merge_boundaries(self) -> None:
        instructions = "## Step 12\r\n/API getHTTP2\t\tcan't 'S I'm aB's 'ſ  \v\f\r\n"
        # In p50k/r50k the final double LF merges only at end of input.
        lines = "!!\n\n" + ("." * 70 + "\n\n") * 33
        cases = (
            ("ababxyz😸前" + "\0" * 12, (11, 18, 20, 20)),
            (instructions * 19 + "   \n\t  ", (458, 496, 555, 577)),
            (lines, (67, 67, 134, 134)),
            (lines + "/", (68, 68, 136, 136)),
            ("0123456789" * 443 + "0000", (1478, 1478, 2216, 2216)),
            ("我愛漢字" * 53 + "A" * 69 + "ß", (223, 329, 488, 488)),
            ("前" * 35 + "输入" + "语言模型" * 67, (170, 304, 812, 812)),
            ("آ" * 53 + "ما" + "سلام" * 90, (144, 377, 468, 468)),
            ("\u0301" * 53 + "é中文𠀀🍡" + "語句" * 80, (220, 382, 437, 437)),
            (
                "\n".join("abcde" * 25 + tail for tail in ("ab", "abc", "abcd")),
                (155, 155, 156, 156),
            ),
            (
                "\n".join("`" * width for width in (32, 127, 128, 129)),
                (208, 208, 109, 109),
            ),
        )
        for text, counts in cases:
            source = Text(text)
            for family, count in zip(FAMILIES, counts, strict=True):
                for name in family:
                    with self.subTest(encoding=name, prefix=text[:16]):
                        self.assertEqual(
                            source.generate(tokenizer=name).usage.tokens, count
                        )

    def test_repeated_blocks_and_edits_obey_the_final_budget(self) -> None:
        path = self.workspace / "insert.txt"
        doc = Document(separator="").append(BLOCK * 143, Source(path), BLOCK * 111)
        cases = (
            (BLOCK, (4590, 5610, 7905, 7905)),
            (BLOCK.replace("世界", "𐐒"), (4593, 5611, 7905, 7905)),
        )
        for insertion, counts in cases:
            path.write_bytes(insertion.encode())
            for family, count in zip(FAMILIES, counts, strict=True):
                name = family[0]
                with self.subTest(encoding=name, insertion=insertion):
                    result = doc.generate(tokenizer=name, budget=Budget(tokens=count))
                    self.assertEqual(result.usage.tokens, count)
                    self.assertEqual(result.text, BLOCK * 143 + insertion + BLOCK * 111)
                    with self.assertRaises(BudgetExceeded) as error:
                        doc.generate(tokenizer=name, budget=Budget(tokens=count - 1))
                    self.assertEqual(error.exception.actual, count)
