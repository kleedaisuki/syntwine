from __future__ import annotations

import json
import unittest
from typing import Literal

from syntwine import (
    JSON,
    BuildOptions,
    Document,
    EncodingError,
    OperationError,
    ParseError,
    Text,
    TypeMismatch,
)
from syntwine import (
    Literal as BinaryLiteral,
)


class JsonEditTests(unittest.TestCase):
    def test_literal_and_computed_keys_resolve_at_the_operation(self) -> None:
        name = "导航\0" + "section." * 12
        source = JSON.from_value({name: "before"})
        edited = source.set(Text(name), "after")
        self.assertEqual(edited.get_text(name).generate().text, "after")
        self.assertEqual(source.get_text(Text(name)).generate().text, "before")
        self.assertEqual(edited.remove(name).generate().value, {})
        for operation, graph in (
            ("json.get", source.get("\ud800")),
            ("json.set", source.set("\ud800", 0)),
            ("json.remove", source.remove("\ud800")),
        ):
            with self.assertRaises(EncodingError) as failure:
                graph.generate()
            self.assertEqual(failure.exception.operation, operation)

    def test_python_projection_skips_shadowed_values_and_owns_containers(self) -> None:
        # The second spelling of "k" contains an integer beyond Python's
        # default conversion limit and must never be projected.
        source = (
            r'{"k":[{"k":"一\u0000😀","n":-0.0}],"\u006b":['
            + "9" * 5000
            + r'],"tail":{"s":"δ\u2028"}}'
        )
        artifact = JSON(source).generate()
        first, second = artifact.value, artifact.value
        expected = {"k": [{"k": "一\0😀", "n": -0.0}], "tail": {"s": "δ\u2028"}}
        self.assertEqual(first, expected)
        assert isinstance(first, dict) and isinstance(first["k"], list)
        first["k"].clear()
        self.assertEqual(second, expected)
        self.assertEqual(artifact.value, expected)
        self.assertEqual(artifact.text, source)

    def test_projection_preserves_unicode_width_and_embedded_nuls(self) -> None:
        values = [
            lead + tail
            for lead in ("ÿ", "Ā", "\u07ff", "\u0800", "\ud7ff", "\ue000", "\uffff")
            for tail in ("\0", "é", "𐀀", "\U0010ffff", "a" * 253, "a" * 254)
        ]
        for ascii_only in (True, False):
            payload = json.dumps(values, ensure_ascii=ascii_only)
            self.assertEqual(JSON(payload).generate().value, values)

    def test_record_index_and_full_projection_agree_across_widths(self) -> None:
        rows = [
            {"id": i, "label": f"列 {i}", "price": i / 8, "visible": True}
            for i in range(600)
        ]
        rows.extend(
            [
                {"id": -(2**71), "label": "", "price": -0.0, "visible": None},
                {"id": 2**80, "label": "🌳", "price": 1.25e-25, "visible": False},
            ]
        )
        text = json.dumps(rows, ensure_ascii=False)
        source = JSON(text)
        self.assertEqual(source.generate().text, text)
        self.assertEqual(source.generate().value, rows)
        self.assertEqual(source.minify().generate().value, rows)
        self.assertEqual(source.get(-1).generate().value, rows[-1])
        self.assertEqual(source.get(len(rows), "end").generate().value, "end")
        with self.assertRaises(TypeMismatch):
            source.get_text(0).generate()
        with self.assertRaises(TypeMismatch):
            source.get("0").generate()
        fork = source.set(-1, None)
        graph = Document(separator=";").append(
            source.get(0).get_text("label"),
            source.minify().get(220).get_text("label"),
            fork.get(-1),
            source.get(-1).get_text("label"),
        )
        self.assertEqual(graph.generate().text, "列 0;列 220;null;🌳")

    def test_row_lookups_across_run_boundaries(self) -> None:
        rows: list[dict[str, object]] = []
        encoded: list[str] = []
        for width, count in ((7, 47), (21, 64), (4, 51), (75, 120)):
            for index in range(count):
                row = {"id": 1000 + len(rows), "name": f"{index:0{width}d}"}
                rows.append(row)
                encoded.append(json.dumps(row))
            marker = {"id": -len(rows), "name": "列"}
            rows.append(marker)
            encoded.append(json.dumps(marker, ensure_ascii=False))
        data = "[ " + ",\r\n ".join(encoded) + " ]"
        source = JSON(data)
        self.assertEqual(source.generate().value, rows)
        order = list(range(0, len(rows), 2)) + list(range(-1, -len(rows), -2))
        selected = Document(separator=",").append(*(source.get(i) for i in order))
        self.assertEqual(
            json.loads(selected.wrap("[", "]").generate().text),
            [rows[i] for i in order],
        )

    def test_equal_row_sizes_can_hide_different_column_widths(self) -> None:
        rows = [
            {"a": "x" * width, "b": "y" * (30 - width), "i": offset + 100}
            for width in (10, 0, 15, 3, 30, 12, 21, 7)
            for offset in range(45)
        ]
        source = JSON(json.dumps(rows))
        self.assertEqual(source.generate().value, rows)

    def test_record_syntax_is_checked_before_projecting_an_earlier_row(self) -> None:
        row = '{"name": "alpha", "n": -123.4E+10}'
        prefix = "[" + (row + ",\n") * 320
        for token in ("-023.4E+10", "-123.4E+ 0", "1.", "12e", "-", "01"):
            bad = prefix + row.replace("-123.4E+10", token) + "]"
            with self.subTest(token=token), self.assertRaises(ParseError):
                JSON(bad).get(0).generate()
        for label in ('ab"de', r"ab\qd", "ab\0de", "ab\tde", "ab\nde"):
            bad = prefix + row.replace("alpha", label) + "]"
            with self.subTest(label=label), self.assertRaises(ParseError):
                JSON(bad).generate()
        for ending in (",]", "", "]x", "]\0"):
            with self.subTest(ending=ending), self.assertRaises(ParseError):
                JSON(prefix + row + ending).generate()

    def test_json_readers_respect_the_end_of_a_borrowed_buffer(self) -> None:
        for size in (2, 20, 500):
            records = [{"text": str(i), "n": i / 2} for i in range(size)]
            data = json.dumps(records).encode()
            stream = BinaryLiteral(b"head" + data + b"\xff]tail")
            source = stream.slice(4, 4 + len(data)).as_json()
            self.assertEqual(source.generate().value, records)
            self.assertEqual(source.get(-1).generate().value, records[-1])
            with self.assertRaises(ParseError):
                stream.slice(4, 3 + len(data)).as_json().generate()

    def test_project_decoded_keys_across_lazy_and_edited_branches(self) -> None:
        catalog = {f"key-{i}": f"entry {i}" for i in range(2048)}
        catalog["\0.μ"] = "界\0"
        body = json.dumps(catalog)[:-1] + r', "key-\u0030": "shadow"}'
        original = JSON('{"messages":' + body + "}")
        messages = original.get("messages")
        edited = messages.set("key-0", "local")
        graph = Document(separator=";").append(
            messages.get_text(Text("key-0")),
            messages.get_text("key-2047"),
            original.minify().get("messages").get_text("\0.μ"),
            edited.get_text("key-0"),
            messages.get_text("key-0"),
            messages.get_text("unknown", "fallback"),
        )
        for mode in ("none", "session"):
            result = graph.generate(options=BuildOptions(cache=mode))
            self.assertEqual(
                result.text, "entry 0;entry 2047;界\0;local;entry 0;fallback"
            )
        self.assertEqual(messages.generate().value, catalog)

    def test_large_source_and_compact_tree_preserve_the_same_number_contract(
        self,
    ) -> None:
        body = (
            r'{"z":"\u0000\u2028\u007f","a":-0,"\u0061":false,'
            r'"n":[18446744073709551615,18446744073709551616,-9223372036854775809,'
            r"5e-324,-0.0,1.12345678901234567,1E+310,1e-9999]}"
        )
        original = " " * 2048 + body
        small, document = JSON(body), JSON(original)
        artifact = document.generate()
        self.assertEqual(artifact.text, original)
        self.assertEqual(artifact.value, small.generate().value)
        self.assertEqual(document.minify().generate().text, body)
        self.assertEqual(document.get("a").generate().value, 0)
        self.assertEqual(
            document.sort_keys().generate().bytes, small.sort_keys().generate().bytes
        )
        self.assertEqual(
            document.select("$.n[*]").generate().bytes,
            small.select("$.n[*]").generate().bytes,
        )

    def test_depth_and_diagnostics_are_independent_of_reader(self) -> None:
        nested = "[" * 100 + "1" + "]" * 100
        self.assertEqual(JSON(" " * 1024 + nested).sort_keys().generate().text, nested)
        for padding in ("", " " * 1024):
            with self.assertRaises(ParseError) as failure:
                JSON(padding + '[1,\n{"broken":}]').generate()
            self.assertEqual(failure.exception.location, "2:11")

    def test_many_projections_reuse_only_the_selected_snapshot(self) -> None:
        fields = {f"key-{i}": f"value {i}" for i in range(1024)}
        initial = JSON.from_value(fields)
        changed = initial.remove("key-0").set("key-0", "new").set("key-1023", "updated")
        query = [f"key-{i}" for i in range(1023, 900, -1)] + ["key-0", "absent"]
        parts = [
            source.get_text(key, "missing")
            for source in (initial, changed, initial)
            for key in query
        ]
        edited = fields | {"key-0": "new", "key-1023": "updated"}
        expected = [
            data.get(key, "missing")
            for data in (fields, edited, fields)
            for key in query
        ]
        self.assertEqual(
            Document(separator=":").extend(parts).generate().text, ":".join(expected)
        )

    def test_wide_merge_keeps_order_and_nested_conflict_paths(self) -> None:
        original = {f"key-{i}": {"before": i} for i in range(800)}
        patch = {f"key-{i}": {"after": i} for i in range(1100, 199, -1)}
        left, right = JSON.from_value(original), JSON.from_value(patch)
        merged = left.merge(right, conflict="error")
        expected = dict(original)
        for key, fields in patch.items():
            expected[key] = original.get(key, {}) | fields
        self.assertEqual(
            merged.generate().text, json.dumps(expected, separators=(",", ":"))
        )
        conflict = right.set("key-700", {"before": 0})
        with self.assertRaises(OperationError) as failure:
            left.merge(conflict, conflict="error").generate()
        self.assertIn('$["key-700"]["before"]', str(failure.exception))
        policy: Literal["left", "right"]
        for policy, value in (("left", 700), ("right", 0)):
            resolved = (
                left.merge(conflict, conflict=policy).get("key-700").get("before")
            )
            self.assertEqual(resolved.generate().value, value)

    def test_wide_objects_keep_first_decoded_key_and_insertion_order(self) -> None:
        catalog = {f"key-{i}": [{"z": i, "a": None}] for i in reversed(range(1024))}
        original = json.dumps(catalog)
        duplicated = original[:-1] + r', "key-\u0030": false, "key-1023": true}'
        parsed = JSON(duplicated)
        self.assertEqual(parsed.generate().text, duplicated)
        for source in (parsed, JSON.from_value(catalog)):
            self.assertEqual(source.generate().value, catalog)
            self.assertEqual(
                source.filter(lambda _: True).generate().text,
                json.dumps(catalog, separators=(",", ":")),
            )
            sorted_text = json.dumps(catalog, sort_keys=True, separators=(",", ":"))
            self.assertEqual(source.sort_keys().generate().text, sorted_text)

    def test_branches_share_history_and_materialize_independently(self) -> None:
        base = JSON('[{"k":0},{"k":1}]')
        branch = base.append_array({"k": 2}, {"k": 3}).remove(-2).set(-1, None)
        left = branch.remove(0).set(0, {"k": 4})
        right = branch.append_array(5).set(-2, {"k": 6})
        output = Document(separator="|").append(
            left, right, base, branch, left.get(0), branch.select("$[1].k"), left
        )
        for mode in ("none", "session"):
            result = output.generate(options=BuildOptions(cache=mode))
            self.assertEqual(
                result.text,
                '[{"k":4},null]|[{"k":0},{"k":1},{"k":6},5]|'
                '[{"k":0},{"k":1}]|[{"k":0},{"k":1},null]|{"k":4}|[1]|[{"k":4},null]',
            )

    def test_shared_edits_keep_their_nested_values_after_forking(self) -> None:
        seed = JSON("[]").append_array({"values": ["α", "β"]}, 0)
        branch = seed.set(-1, {"values": [3]})
        graph = Document(separator="/").append(
            branch.append_array(4), branch.remove(0), branch, seed
        )
        self.assertEqual(
            graph.generate().text,
            '[{"values":["α","β"]},{"values":[3]},4]/[{"values":[3]}]/'
            '[{"values":["α","β"]},{"values":[3]}]/[{"values":["α","β"]},0]',
        )

    def test_multiple_python_keys_with_the_same_json_name(self) -> None:
        class Tag(str):
            __hash__ = str.__hash__

            def __eq__(self, other: object) -> bool:
                return isinstance(other, Tag) and super().__eq__(other)

        values = {Tag("x"): 1, "x": 2, "y": 3, Tag("y"): 4}
        self.assertEqual(len(values), 4)
        self.assertEqual(JSON.from_value(values).generate().text, '{"x":1,"y":3}')

    def test_object_edits_keep_order_and_observe_original_projection(self) -> None:
        original = JSON('  { "b": "one", "a": "x" } ')
        parent = original.set("a", "two").set("b", "zero")
        child = parent.remove("b").set("b", parent.get_text("a")).set("a", None)
        rendered = Document(separator="/").append(child, parent, original)
        self.assertEqual(
            rendered.generate().text,
            '{"a":null,"b":"two"}/{"b":"zero","a":"two"}/  { "b": "one", "a": "x" } ',
        )

    def test_validation_precedes_downstream_effects(self) -> None:
        seen: list[str] = []
        before = Text("first").tap(seen.append)
        after = Text("unreached").tap(seen.append)
        invalid = JSON("[]").append_array(before).remove(-1).set(0, "x")
        with self.assertRaises(OperationError) as error:
            invalid.append_array(after).generate()
        self.assertEqual(error.exception.operation, "json.set")
        with self.assertRaises(TypeMismatch):
            JSON("{}").set("ok", None).append_array(after).generate()
        self.assertEqual(seen, ["first"])
