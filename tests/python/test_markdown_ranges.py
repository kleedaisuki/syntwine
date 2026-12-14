from _support import WorkspaceTest
from syntwine import MD, DecodeError, Document, OperationError, Source, Text


class MarkdownRanges(WorkspaceTest):
    def test_prepend_evaluates_base_first_and_keeps_repeated_parts(self) -> None:
        visits: list[str] = []

        def watch(text: str) -> str:
            visits.append(text)
            return text

        base = Text("base").map(watch).as_md()
        earlier = Text("earlier").map(watch).as_md()
        later = Text("later").map(watch).as_md()
        guide = base.prepend(earlier, later, earlier)
        self.assertEqual(guide.generate().text, "earlier\n\nlater\n\nearlier\n\nbase")
        self.assertEqual(visits, ["base", "earlier", "later"])
        visits.clear()
        mixed = base.append(earlier, "middle", later)
        self.assertEqual(mixed.generate().text, "base\n\nearlier\n\nmiddle\n\nlater")
        self.assertEqual(visits, ["base", "earlier", "later"])

    def test_edit_keeps_sliced_sources_and_line_boundaries(self) -> None:
        prefix = "# Start\r\n" + "α" * 800 + "\r\n"
        suffix = "# End\r\n" + "ω" * 800
        guide = MD(prefix + "# Middle\r\nbody\r\n" + suffix)
        replacement = guide.section("End").append(MD("tail"))
        changed = guide.replace_section("Middle", replacement)
        expected = prefix + suffix + "\n\ntail\n" + suffix
        self.assertEqual(changed.generate().value.source, expected)
        self.assertEqual(changed.section("End", -1).generate().text, suffix)
        self.assertEqual(
            guide.remove_section("Middle").generate().text, prefix + suffix
        )

    def test_append_and_prepend_keep_short_crlf_fragments(self) -> None:
        blocks = ["a\n", "\r\n", "", "\n", "b\r\n", "C"]
        expected = "a\n\r\n\nb\r\n\r\nC"
        base = "X" * 2048
        root = MD(base)
        chain = root
        for block in blocks:
            chain = chain.append(MD(block))
        for expr in (chain, root.append(*blocks)):
            self.assertEqual(expr.generate().value.source, base + "\n\n" + expected)
        self.assertEqual(
            root.prepend(*blocks).generate().text, expected + "\n\n" + base
        )
        self.assertEqual(root.generate().text, base)
        split = MD("before\r").append("\nbody", "", "\r", "\n", "tail")
        self.assertEqual(split.generate().text, "before\r\r\n\nbody\r\n\r\r\n\ntail")

    def test_gap_crosses_part_and_scan_boundaries(self) -> None:
        for width in range(1, 98):
            for newline in ("\n", "\r", "\r\n"):
                with self.subTest(width=width, newline=newline):
                    left = "x" * width + newline + " \t" + newline
                    right = " " * 37 + newline + "end"
                    # The break between Parts can also split CRLF.
                    doc = Document(format="md", separator="").append(
                        left[:-1], left[-1:] + right
                    )
                    self.assertEqual(doc.squish().generate().text, left + "end")

    def test_gap_candidates_need_independent_blocks(self) -> None:
        for source in (
            "before\n\n\n[x]: /url\n\n\nnext",
            "- first\n\n\n    nested\n\n\n- second",
            "~~~\r\nfirst\r\n\r\n\r\nnext\r\n~~~",
            "first\r\n\r\nsecond\r\n\r\n",
            "word" * 11 + "\n\n\v\n" + "tail" * 10,
            "word" * 23 + "\r\n\r\n\0\r\n" + "tail" * 10,
        ):
            with self.subTest(source=source):
                result = Document(format="md").append(MD(source)).squish().generate()
                self.assertEqual(result.text, source)

    def test_validation_precedes_gap_filter(self) -> None:
        with self.assertRaises(DecodeError):
            Document(format="raw").append(b"\xff").squish("md").generate()

    def test_sparse_gaps_respect_open_containers_and_reference_definitions(
        self,
    ) -> None:
        prose = "A paragraph. " * 120
        protected = (
            "\ufeff~~~rust\r\n\r\n"
            f"{prose}\r\n\r\n# inside code\r\n\r\n\r\nbody\r\n~~~\r\n\r\n"
            "<!--\r\n\r\n# inside HTML\r\n\r\n\r\nbody\r\n-->\r\n\r\n"
            "- list\r\n\r\n\r\n    child\r\n\r\n"
            "[ref]: /url\r\n\r\n\r\n"
        )
        first = protected + f"Title\r\n=====\r\n\r\n{prose}\r\n \t\r\n"
        last = "# Last\r\n\r\n[ref]"
        guide = MD(first + "\t\r\n" + last)
        titles = [item["title"] for item in guide.headings().generate().value]
        self.assertEqual(titles, ["Title", "Last"])
        doc = Document(format="md").append(guide).squish()
        self.assertEqual(doc.generate().text, first + last)

    def test_outline_and_links_can_read_one_document_in_either_order(self) -> None:
        section = "# Start\n\n" + "中文\0" * 400 + "\n\n[body][ref]\n\n"
        guide = MD(section + "# Last\n\n[ref]: /url\n")
        start = guide.section("Start")
        url = guide.links().map(lambda links: links[0]["url"])
        for nodes, expected in (
            ((start, url), section + "|/url"),
            ((url, start), "/url|" + section),
        ):
            doc = Document(separator="|").append(*nodes)
            self.assertEqual(doc.generate().text, expected)

    def test_heading_immediately_after_fence_at_eof(self) -> None:
        for marker in ("~~~", "```"):
            fenced = marker + "md\n# Hidden\n" + "x" * 1100 + "\n" + marker
            guide = MD(fenced + "\n\n" + fenced + "\n# Visible")
            self.assertEqual(guide.section("Visible").generate().text, "# Visible")
            self.assertEqual(len(guide.headings().generate().value), 1)

    def test_heading_reference_uses_the_document_expansion_budget(self) -> None:
        # cmark accounts for references in source order. The body exhausts
        # the shared allowance before the heading's final reference.
        title = "[Title][ref]"
        last = f"# {title}\n\n[ref]: /" + "x" * 600 + "\n"
        guide = MD("[before][ref]\n\n" * 300 + last)
        self.assertEqual(guide.headings().generate().value[0]["title"], title)
        self.assertEqual(guide.section(title).generate().text, last)

    def test_codeblock_fence_uses_the_longest_joined_run(self) -> None:
        body = Document("raw").append("α``", "``β")
        self.assertEqual(body.codeblock().generate().text, "`````\nα````β\n`````\n")
        source = MD("~~~\r\n").codeblock("~`")
        self.assertEqual(source.generate().text, "~~~~ ~`\n~~~\r\n~~~~\n")

    def test_shared_outline_respects_containers_occurrences_and_edits(self) -> None:
        path = self.workspace / "guide.md"
        first = "# Setup\r\nA\r\n## Child\r\nB\r\n"
        quote = "> # Setup\r\n> D\r\n"
        second = "# Setup\r\nC\r\n" + quote + "\r\n"
        path.write_bytes((first + second + "# Last\r\n").encode())
        guide = Source(path).as_md()
        doc = Document(separator="|").append(
            guide.section("Setup", -1),
            guide.section("Setup", 0),
            guide.section("Setup", -2),
            guide.remove_section("Setup", 0).section("Setup", 0),
        )
        self.assertEqual(doc.generate().text, f"{quote}|{first}|{second}|{second}")
        path.write_bytes((first + "# Last\r\n").encode())
        with self.assertRaisesRegex(
            OperationError, "Markdown section not found: Setup"
        ):
            doc.generate()
