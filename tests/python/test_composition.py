from __future__ import annotations

from typing import Literal as Choice

from _support import WorkspaceTest
from syntwine import (
    Budget,
    BudgetExceeded,
    BuildOptions,
    DecodeError,
    Document,
    Literal,
    SerializationError,
    Source,
    Text,
)
from syntwine.telemetry import TelemetryConfig


class CompositionTests(WorkspaceTest):
    def test_edges_span_empty_chunks_and_segmented_separators(self) -> None:
        separator = b"\x00" + b"/" * 1024
        sep = Literal(separator[:64]).concat(separator[64:])
        graph = Document("raw", sep).append(b"", b"A", b"", b"B", b"")
        data = separator.join([b"", b"A", b"", b"B", b""])
        literal = graph.as_literal()
        for n in (0, 1, 63, 64, 65, 1024, 1025, 1026, 1027, 2049, 3072, len(data)):
            left, right = data[:n], data[len(data) - n :]
            self.assertTrue(literal.starts_with(left).generate().value)
            self.assertTrue(literal.ends_with(right).generate().value)
            matched = graph.ensure_prefix(left).ensure_suffix(right)
            self.assertEqual(matched.generate().bytes, data)
        self.assertFalse(literal.starts_with(data + b"!").generate().value)
        self.assertFalse(literal.ends_with(b"X" + data[1:]).generate().value)
        changed = graph.ensure_suffix(b"]").ensure_prefix(b"[")
        self.assertEqual(changed.generate().bytes, b"[" + data + b"]")

    def test_persistent_streams_keep_versions_and_operand_order(self) -> None:
        recorded: list[str] = []
        seen: list[bytes] = []
        left, right = Text("<").tap(recorded.append), Text(">").tap(recorded.append)
        first = Document("raw").append("A").wrap(left, right)
        many = first
        for _ in range(2047):
            many = many.wrap(left, right)
        graph = many.append("B").tap(seen.append).wrap(b"[", b"]")
        expected = b"<" * 2048 + b"AB" + b">" * 2048
        self.assertEqual(graph.generate().bytes, b"[" + expected + b"]")
        self.assertEqual(seen, [expected])
        self.assertEqual(recorded, ["<", ">"] * 2048)
        self.assertEqual(first.generate().value, b"<A>")
        with self.assertRaises(BudgetExceeded) as error:
            many.budget(Budget(bytes=10)).generate()
        self.assertEqual(error.exception.actual, 4097)

    def test_repeated_layout_can_supply_separators_and_whole_rows(self) -> None:
        unit = Document("raw").append(b"\0", b"!", b"")
        marker = Document("raw", unit).append(b"(", unit, b")")
        body = Document("raw", marker).extend([unit, marker, unit] * 100)
        row = b"\0!"
        sep = b"(" + row * 3 + b")"
        expected = sep.join([row, sep, row] * 100)
        result = body.generate(tokenizer="cl100k_base")
        self.assertEqual(result.bytes, expected)
        self.assertEqual(result.value, expected)
        self.assertEqual(
            result.usage.tokens,
            Literal(expected).generate(tokenizer="cl100k_base").usage.tokens,
        )

    def test_call_arguments_keep_python_identity_and_fresh_containers(self) -> None:
        class Tag(str):
            pass

        tag = Tag("source")
        extra: list[object] = [tag, Text("field")]
        calls: list[str] = []

        def annotate(value: str, fields: list[object], *, title: str) -> str:
            self.assertIs(fields[0], tag)
            self.assertEqual(fields, [tag, "field"])
            fields.clear()
            return f"{title}:{value}"

        expr = Text("value").pipe(
            annotate, extra, title=Text("header").tap(calls.append)
        )
        extra.clear()
        for _ in range(2):
            self.assertEqual(expr.generate().text, "header:value")
        self.assertEqual(calls, ["header", "header"])

    def test_scalars_split_across_parts_separators_and_nested_values(self) -> None:
        for scalar in ("é", "界", "😸"):
            raw = scalar.encode()
            for cut in range(1, len(raw)):
                with self.subTest(scalar=scalar, cut=cut):
                    left = Literal(b"A").concat(raw[:cut])
                    right = Document("raw").append(raw[cut:], b"\0")
                    doc = Document(separator="").append(left, right)
                    result = doc.generate(budget=Budget(characters=3))
                    self.assertEqual(result.text, f"A{scalar}\0")
                    self.assertEqual(result.usage.characters, 3)
                    self.assertEqual(result.value, result.bytes)
                    self.assertEqual(doc.as_md().generate().value.source, result.text)
                    with self.assertRaises(BudgetExceeded) as error:
                        doc.budget(Budget(characters=2)).generate()
                    self.assertEqual(error.exception.actual, 3)

        joined = Document(separator=b"\x9f\x98").append(b"\xf0", b"\xb8")
        self.assertEqual(joined.generate().text, "😸")
        invalid = Document("raw", b"\xa0").append(b"\xed", b"\x80")
        self.assertIsNone(invalid.generate().usage.characters)
        with self.assertRaises(DecodeError):
            invalid.as_text().generate()
        with self.assertRaises(SerializationError):
            Document().append(invalid).generate()

    def test_shared_binary_rows_can_start_and_end_inside_a_scalar(self) -> None:
        # Every intermediate row fails standalone UTF-8 validation. Its two
        # neighbors supply the missing bytes at opposite ends.
        scalar = "😸".encode()
        for split in range(1, len(scalar)):
            head, tail = scalar[:split], scalar[split:]
            row = Document("raw").append(tail, b"x", head)
            for _ in range(13):
                row = Document("raw").append(row, row)
            wrapped = Document("text", "").append(head, row, tail)
            result = wrapped.generate(budget=Budget(characters=2 * 8192 + 1))
            self.assertEqual(result.text, "😸x" * 8192 + "😸")
            with self.assertRaises(SerializationError):
                Document("text", "").append(head, row, b"!").generate()

    def test_nested_text_and_binary_joins_cross_post_boundaries(self) -> None:
        seed = Text("a").concat("é", "😸")
        separator = Text(":").concat(" ")
        text = separator.join([seed, seed, "tail"]).concat("\n")
        self.assertEqual(text.generate().value, "aé😸: aé😸: tail\n")
        payload = Literal(b"").concat(text.encode(), b"end")
        inner = Document("raw").append(payload).wrap(b"[", b"]")
        observed: list[bytes] = []
        graph = (
            Document("raw")
            .append(inner, inner)
            .replace(b"end][a", b"+")
            .tap(observed.append)
            .wrap(b"<", b">")
        )
        expected = (
            b"[" + text.generate().bytes + b"+" + text.generate().bytes[1:] + b"end]"
        )
        result = graph.write(self.workspace / "joined")
        self.assertEqual(observed, [expected])
        self.assertEqual(result.bytes, b"<" + expected + b">")
        self.assertEqual(result.bytes, (self.workspace / "joined").read_bytes())

    def test_logical_joins_and_cached_prefixes_survive_a_file_change(self) -> None:
        path = self.workspace / "part"
        leaf = Source(path)
        chain = Document("raw").append(leaf, leaf)
        for _ in range(62):
            chain = Document("raw").append(chain, leaf)
        graph = Document("raw").append(chain, chain)
        trace = TelemetryConfig(enabled=True, max_events=5000)
        for body in ("first", "中文\0😸"):
            raw = body.encode()
            path.write_bytes(raw)
            result = graph.generate(telemetry=trace)
            self.assertEqual(result.bytes, raw * 128)
            self.assertEqual(result.usage.characters, len(body) * 128)
            self.assertEqual(result.sources, [str(path)])
            assert result.trace is not None
            sizes = [
                span["output_bytes"]
                for span in result.trace["spans"]
                if span["name"] == "parts.join"
            ]
            self.assertEqual(sizes, [n * len(raw) for n in (*range(2, 65), 128)])

    def test_budget_and_callback_order_at_implicit_boundaries(self) -> None:
        calls: list[str] = []

        def count(text: str) -> int:
            calls.append(text)
            return len(text)

        inner = Document("raw").append("a", "b").budget(Budget(tokens=2))
        # A cast or Markdown edit produces a distinct logical serialization.
        for graph in (
            inner.as_text(),
            inner.as_md(),
            inner.as_md().render(),
            inner.as_literal().concat(),
            Document("md").append(inner).squish(),
        ):
            calls.clear()
            result = graph.generate(tokenizer=count)
            self.assertEqual(result.usage.tokens, 2)
            self.assertEqual(calls, ["ab", "ab"])

        calls.clear()
        result = inner.as_literal().generate(tokenizer=count)
        self.assertEqual(result.usage.tokens, 2)
        self.assertEqual(calls, ["ab"])

        mode: Choice["none", "session"]
        for mode in ("none", "session"):
            calls.clear()
            graph = Document("raw").append(
                inner.budget(Budget(tokens=1)), Text("later").tap(calls.append)
            )
            with self.assertRaises(BudgetExceeded) as error:
                graph.generate(options=BuildOptions(cache=mode), tokenizer=count)
            self.assertEqual(error.exception.actual, 2)
            self.assertEqual(calls, ["ab"])
