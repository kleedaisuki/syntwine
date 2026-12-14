from __future__ import annotations

import json
import tomllib

from _support import WorkspaceTest
from syntwine import TOML, Document, Literal, ParseError, Source


class TableViewTests(WorkspaceTest):
    def test_runs_keep_each_section_and_validate_the_entire_catalog(self) -> None:
        rows = [
            f"[node{i:03}] # edition {i:03}\r\n"
            f'title = "Item {i:03}"\r\nweight = +{100 + i}\r\n\r\n'
            for i in range(64)
        ]
        rows[30] = '[node030]\nweight = -1\ntitle = "雪"\n'
        source = "".join(rows)
        catalog = TOML(source)
        self.assertEqual(catalog.generate().bytes, source.encode())
        self.assertEqual(catalog.generate().value, tomllib.loads(source))
        for i in (0, 9, 29, 30, 31, 51, 63):
            part = catalog.table(f"node{i:03}").generate()
            self.assertEqual(part.value, tomllib.loads(rows[i])[f"node{i:03}"])
            self.assertEqual(
                part.text,
                rows[i].split("] ", 1)[-1] if i != 30 else rows[i].split("\n", 1)[1],
            )

        for original, invalid in (
            ("node052", "node002"),
            ("+152", "+052"),
            ("Item 052", "Item \x7f52"),
            ("Item 052", r"Item \q2"),
            ("Item 052", 'Item "52'),
            ("weight = +152", "title  = +152"),
        ):
            altered = rows.copy()
            altered[52] = altered[52].replace(original, invalid)
            with self.subTest(invalid=invalid), self.assertRaises(ParseError):
                TOML("".join(altered)).table("node002").generate()

    def test_catalog_views_are_exact_independent_source_ranges(self) -> None:
        body = (
            '# retained\r\nlabel = "Klee 雪" # text\r\n'
            "detail = { version = -2, current = true }\r\n"
            "description = '''one\r\ntwo'''\r\n# next\r\n"
        )
        source = (
            "repo = 'example'\r\n[zzz]\r\nflag = true\r\n"
            f"  ['value.key']  {body}"
            "  [empty]\r\n [last]    # end"
        )
        catalog = TOML(source)
        row = catalog.table('"value.key"')
        result = (
            Document(separator="\0")
            .append(row, catalog.get("empty"), catalog.table("last"), row.root())
            .generate()
        )
        self.assertEqual(result.text.split("\0"), [body, "", "# end", source])
        self.assertEqual(row.generate().value, tomllib.loads(body))
        self.assertEqual(
            row.keys().generate().value, ["label", "detail", "description"]
        )
        self.assertEqual(row.to_json().generate().value, tomllib.loads(body))
        self.assertEqual(row.get("detail.version").generate().value, -2)
        self.assertEqual(
            TOML("").set("copy", row).generate().value["copy"], tomllib.loads(body)
        )
        updated = row.set("label", "A").root().generate().value["value.key"]
        assert isinstance(updated, dict)
        self.assertEqual(updated["label"], "A")
        self.assertEqual(catalog.generate().value, tomllib.loads(source))

    def test_catalog_checks_every_declaration_before_delivering_a_view(self) -> None:
        prefix = "[catalog]\ncode = 1\n"
        for suffix, location in (
            ("code = 3", "3:8"),
            ('"code" = 2', "3:10"),
            ("['catalog']\n", "3:1"),
            ('arr = {a=1, "a"=2}', "3:17"),
            ("new = 02", "3:9"),
            ("new = 9223372036854775808", "3:26"),
            (r'new = "\x21"', "3:9"),
            ('new = "\x00"', "3:8"),
            ("new = 1\r", "3:9"),
            ("new = false#ok\x7f", "3:15"),
            ("new = {ok=true,}", "3:16"),
        ):
            with self.subTest(suffix=suffix), self.assertRaises(ParseError) as failure:
                TOML(prefix + suffix).table("catalog").generate()
            self.assertEqual(failure.exception.location, location)
        for suffix in (
            "[later]\n" + "".join(f"k{i}=0\n" for i in range(32)) + "'k27'=1",
            "[later]\nextra=1\n[other]\nextra=2\n[later]",
            "[later]\nextra=1\n'extra'=true",
            "[later]\nextra=1\nextra=2",
        ):
            with self.subTest(suffix=suffix), self.assertRaises(ParseError):
                TOML(prefix + suffix).table("catalog").generate()
        with self.assertRaises(ParseError):
            Literal(prefix.encode() + b"[later]\n# \xff").as_toml().generate()
        with self.assertRaises(ParseError):
            TOML('name = "Klee"\n[other]\n["name"]').generate()

    def test_adjacent_sections_can_share_a_prefix_and_change_schema(self) -> None:
        fields = "".join(f"k{i} = {i}\n" for i in range(12))
        shared = "[a]\n" + fields + "[b]\n" + fields
        mixed = shared + "[c]\nk0 = true\nk1 = 'a'\n'k4' = 12\n[d]\nk0 = -1"
        self.assertEqual(TOML(mixed).generate().value, tomllib.loads(mixed))
        for change in ("'k0' = 1", "k11 = 4", "[c]\nk0 = 00", "[c]\nk0 = 1\nk1 = '"):
            with self.subTest(change=change), self.assertRaises(ParseError):
                TOML(shared + change).table("a").generate()

    def test_catalog_stops_at_the_end_of_a_borrowed_slice(self) -> None:
        body = b"[alpha]\nlabel = 'build settings'\n[beta]\nvalue = 12"
        stream = Literal(b"ignore" + body + b"34\n[trailing]\n")
        catalog = stream.slice(6, 6 + len(body)).as_toml()
        self.assertEqual(catalog.generate().bytes, body)
        self.assertEqual(catalog.table("beta").generate().value, {"value": 12})
        with self.assertRaises(ParseError):
            stream.slice(6, 6 + len(body) - 2).as_toml().generate()

    def test_bad_table_key_reports_the_first_character(self) -> None:
        with self.assertRaisesRegex(ParseError, "expected bare key") as failure:
            TOML("a=1\n[@]\n").generate()
        self.assertEqual(failure.exception.location, "2:2")
        with self.assertRaises(ParseError) as bare:
            TOML("μ = 3").generate()
        self.assertEqual(bare.exception.location, "1:1")
        self.assertEqual(TOML('"μ" = 3').generate().value, {"μ": 3})

    def test_numeric_array_wrapping_keeps_serialized_boundaries(self) -> None:
        for values, multiline in (
            ([0.1] * 25, False),
            ([0.1] * 30, True),
            ([1e-8], False),
            ([1e-100], True),
            ([-(2**63)], True),
            ([float("nan")], True),
            ([float("inf"), float("-inf")], False),
        ):
            with self.subTest(values=values):
                result = TOML("").set("values", values).generate()
                self.assertEqual(result.text.startswith("values = [\n"), multiline)
                self.assertEqual(len(tomllib.loads(result.text)["values"]), len(values))

    def test_wide_table_conversion_keeps_order_and_nested_values(self) -> None:
        source = "".join(
            f'"k.{i:04d} 名" = [{{id = {i}, enabled = true}}]\n'
            for i in reversed(range(600))
        )
        result = json.loads(TOML(source).to_json().generate().bytes)
        expected = tomllib.loads(source)
        self.assertEqual(result, expected)
        self.assertEqual(list(result), sorted(expected))

    def test_interleaved_sections_keep_source_order_and_comments(self) -> None:
        source = (
            "[agent.meta]  # early\n"
            'name = "Klee"    # keep\n'
            "[other]\n"
            'title = "Elsewhere"\n'
            "[agent] # main\n"
            "enabled=true\n"
            '[agent."资源.id"]\n'
            'folder = "本地"\n'
            "[[agent.rule]]\n"
            "id = 4\n"
            "[agent.rule.limits]\n"
            "bytes = 100\n"
            "[other.meta]\n"
            "x = 2\n"
            "[[agent.rule]]\n"
            "id = 7\n"
        ).replace("\n", "\r\n")
        catalog = TOML(source)
        agent = catalog.table("agent")
        output = Document(separator="\0").append(
            agent, catalog.get("other"), agent.table("meta"), agent.table('"资源.id"')
        )
        parts = output.generate().text.split("\0")
        self.assertEqual(
            parts[0],
            (
                "# main\nenabled=true\n"
                '[meta]  # early\nname = "Klee"    # keep\n'
                '["资源.id"]\nfolder = "本地"\n'
                "[[rule]]\nid = 4\n[rule.limits]\nbytes = 100\n[[rule]]\nid = 7\n"
            ).replace("\n", "\r\n"),
        )
        self.assertEqual(parts[1], 'title = "Elsewhere"\r\n[meta]\r\nx = 2\r\n')
        self.assertEqual(parts[2], '# early\r\nname = "Klee"    # keep\r\n')
        self.assertEqual(parts[3], 'folder = "本地"\r\n')
        self.assertEqual(tomllib.loads(parts[0]), tomllib.loads(source)["agent"])

    def test_views_follow_their_own_snapshot_after_edit_and_reread(self) -> None:
        path = self.workspace / "catalog.toml"
        catalog = Source(path).as_toml()
        original = catalog.table("service")
        changed = original.set("port", 1234)
        output = Document(separator="\0").append(
            original, changed, changed.root().table("fallback"), original
        )
        for port, ending in ((80, "\n"), (8080, "\r\n")):
            source = (
                f"fallback = {{ port = {port} }}\n[service]\nport = {port} # chosen\n"
            )
            path.write_bytes(source.replace("\n", ending).encode())
            parts = output.generate().text.split("\0")
            self.assertEqual(parts[0], f"port = {port} # chosen{ending}")
            self.assertEqual(parts[1], f"port = 1234 # chosen{ending}")
            self.assertEqual(tomllib.loads(parts[2]), {"port": port})
            self.assertEqual(parts[3], parts[0])
