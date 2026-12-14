from __future__ import annotations

import unittest
import xml.etree.ElementTree as ET
from concurrent.futures import ThreadPoolExecutor

from syntwine import XML, BuildOptions, Document, ParseError, XMLValue, operation


class XmlViewTests(unittest.TestCase):
    def test_row_data_and_mixed_text_before_and_after_xpath(self) -> None:
        rows = [
            f"""<row id='{i}' note="it's > {i}"><v>{i}🌱</v>\r\n tail {i}</row>"""
            for i in range(37)
        ]
        declaration = "\ufeff<?xml version='1.0' encoding='utf-8' standalone='yes'?>"
        raw = (
            declaration + "\n<r>first\r" + "\r\r\n".join(rows) + "<end/> last</r> "
        ).encode()
        original = ET.fromstring(raw)
        text = "".join(original.itertext())
        root = XML(raw)
        self.assertEqual(root.generate().value.source, raw)
        self.assertEqual(root.text("|").generate().text, text)
        projected = root.xpath("//row").xpath("v").text("|")
        joined = Document(separator=";").append(projected, root.text("|"))
        titles = "|".join(f"{i}🌱" for i in range(len(rows)))
        self.assertEqual(joined.generate().text, f"{titles};{text}")
        changed = root.set_attr("seen", "yes").generate().bytes
        self.assertTrue(
            changed.startswith(
                b'<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            )
        )
        edited = ET.fromstring(changed)
        self.assertEqual(edited.attrib, {"seen": "yes"})
        self.assertEqual("".join(edited.itertext()), text)
        self.assertEqual(root.generate().bytes, raw)

    def test_malformed_row_fails_during_parse_at_its_original_line(self) -> None:
        rows = [b"<item id='1'>ok</item>"] * 32
        malformed = [
            b"<item id='2' id='3'/>",
            b"<item id='2'other='3'/>",
            b"<item id='2'>bad</nope>",
            b"<item id='2'>x]]></item>",
            b"<item id='2'>\x00</item>",
            b"<item id='2'>\xed\xa0\x80</item>",
            b"<item id='2'>\xef\xbf\xbe</item>",
            b"<item id='2'>\xef\xbf\xbf</item>",
            b"<item id='\x03'>ok</item>",
        ]
        for i in (0, 15, 31):
            for bad in malformed:
                body = b"\n".join([*rows[:i], bad, *rows[i + 1 :]])
                with self.subTest(row=i, bad=bad):
                    with self.assertRaises(ParseError) as error:
                        XML(b"<r>\n" + body + b"\n</r>").generate()
                    self.assertEqual(
                        (error.exception.location or "").split(":")[0], str(i + 2)
                    )

    def test_unqualified_xpath_steps_on_nested_contexts(self) -> None:
        root = XML(
            '<r xmlns:q="urn:q"><item id="a" q:id="x"><v>A</v>'
            '<item id="b"><q:v>X</q:v><v>B</v></item><v>C</v></item>'
            '<item id="d"><v xmlns="urn:d">Y</v><v>D</v></item></r>'
        )
        rows = root.xpath("//item")
        self.assertEqual(rows.xpath("v").text("|").generate().text, "A|B|C|D")
        self.assertEqual(rows.xpath("@id").text("|").generate().text, "a|b|d")

    def test_retained_value_shares_one_original_across_reads_and_edits(self) -> None:
        data = b"<r>" + b"<item id='1'>x</item>" * 128 + b"</r>"
        retained = XML(data).generate().value

        @operation(input=XML, output=XML)
        def reuse(_: XMLValue) -> XMLValue:
            return retained

        root = XML("<stub/>").pipe(reuse)
        rows = root.xpath("//item").xpath("@id").text()
        edited = root.set_text("edited")
        queries = (root, rows, edited, root.text())

        def read(i: int) -> bytes:
            return queries[i % 4].generate().bytes

        with ThreadPoolExecutor(max_workers=4) as pool:
            out = list(pool.map(read, range(32)))
        self.assertEqual(out, [data, b"1" * 128, b"<r>edited</r>", b"x" * 128] * 8)

    def test_short_text_survives_projection_copy_and_edit(self) -> None:
        words = ["1", "四", "a" * 7, "b" * 8, "c" * 15, "d" * 16, "🌷" * 4]
        body = "".join(f"<v>{s}</v>" for s in words)
        root = XML("<r>" + body + "</r>")
        values = root.xpath("//v")
        edited = values.set_attr("lang", "en")
        doc = Document(separator=";").append(
            values.xpath("text()").text("|"), edited, root
        )
        changed = "".join(f'<v lang="en">{s}</v>' for s in words)
        self.assertEqual(
            doc.generate().text, "|".join(words) + f";{changed};<r>{body}</r>"
        )

    def test_merge_overlapping_xpath_results_in_document_order(self) -> None:
        rows = [
            f'<item id="{i}"><q:title>T{i}</q:title><tail>Y{i}</tail></item>'
            for i in range(129)
        ]
        root = XML('<r xmlns:q="urn:title">' + "".join(rows) + "</r>")
        items = root.xpath("//item")
        # Each context repeats the previous title and emits the next tail early.
        selected = items.xpath(
            "@id | q:title/text() | preceding-sibling::item[1]/q:title/text()"
            " | following-sibling::item[1]/tail"
        )
        expected = ["0", "T0"]
        for i in range(1, len(rows)):
            expected.extend([str(i), f"T{i}", f"Y{i}"])
        self.assertEqual(selected.text("|").generate().text, "|".join(expected))
        first = items.find("following-sibling::item[1]/tail | q:title")
        self.assertEqual(
            first.generate().text, '<q:title xmlns:q="urn:title">T0</q:title>'
        )
        self.assertEqual(items.xpath("missing").generate().bytes, b"")

    def test_one_projection_preserves_other_queries_on_the_same_tree(self) -> None:
        root = XML('<r f="R"><a x="A"><b y="c">B</b></a>C</r>')
        projected = root.xpath("//*").xpath("@* | *").text()
        mixed = root.xpath("//node() | //@*").text("|")
        doc = Document(separator=";").append(projected, mixed)
        for mode in ("session", "none"):
            result = doc.generate(options=BuildOptions(cache=mode))
            self.assertEqual(result.text, "RBABc;BC|R|B|A|B|c|B|C")

    def test_xml_source_preserves_original_encoding_through_joins(self) -> None:
        original = (
            b'<?xml version="1.0" encoding="ISO-8859-1"?><data><a>caf\xe9</a></data>'
        )
        root = Document(format="raw").append(original[:34], original[34:]).as_xml()
        artifact = root.generate()
        self.assertEqual(artifact.bytes, original)
        self.assertEqual(artifact.value.source, original)
        self.assertEqual(root.serialize().generate().bytes, original)
        self.assertEqual(root.xpath("//a").text().generate().text, "café")
