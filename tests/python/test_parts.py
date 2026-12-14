from __future__ import annotations

import random
import unittest

from syntwine import Document, Text


class DocumentPartsTests(unittest.TestCase):
    def test_edit_shared_layout(self) -> None:
        rng = random.Random(3517)
        parts = [Text(str(i)) for i in range(1025)]
        ids = [part.inspect()["root"] for part in parts]
        order = list(range(len(parts)))
        doc = Document(separator="|").extend(parts).wrap("<", ">")
        original = doc
        snapshots: list[tuple[Document, list[int]]] = []
        for i in range(1536):
            part = rng.randrange(len(parts))
            index = rng.randrange(-len(order), len(order))
            match rng.randrange(6):
                case 0:
                    doc = doc.prepend(parts[part], parts[0])
                    order[:0] = [part, 0]
                case 1:
                    doc += parts[part]
                    order.append(part)
                case 2:
                    doc = doc.insert(index, parts[part])
                    order.insert(index, part)
                case 3:
                    doc = doc.replace_part(index, parts[part])
                    order[index] = part
                case 4:
                    doc = doc.remove(index)
                    del order[index]
                case _:
                    doc = doc.slice_parts(1, -1)
                    order = order[1:-1]
            if i % 127 == 0:
                snapshots.append((doc, order.copy()))
        snapshots.extend([(doc, order), (original, list(range(len(parts))))])
        for version, expected in snapshots:
            self.assertEqual(
                version.generate().text, "<" + "|".join(map(str, expected)) + ">"
            )
            graph = version.inspect()
            root = next(n for n in graph["nodes"] if n["node_id"] == graph["root"])
            self.assertEqual(
                root["dependencies"][-len(expected) :], [ids[i] for i in expected]
            )

    def test_both_ends_cross_chunk_boundaries(self) -> None:
        seen: list[str] = []
        items = [Text(str(i)).tap(seen.append) for i in range(130)]
        middle = Document(separator=",").extend(items[64:66])
        doc = (
            middle.prepend(*items[62:64]).prepend(*items[:62]).extend(iter(items[66:]))
        )
        for _ in range(96):
            doc = doc.insert(-1000, items[0]).insert(1000, items[-1])
        self.assertEqual(seen, [])
        self.assertEqual(doc.slice_parts(130, 125).generate().bytes, b"")
        self.assertEqual(seen, [])
        selected = doc.slice_parts(96, -96)
        self.assertEqual(selected.generate().text, ",".join(map(str, range(130))))
        self.assertEqual(seen, list(map(str, range(130))))
        self.assertEqual(middle.generate().text, "64,65")
        seen.clear()
        doc.generate()
        self.assertEqual(seen, ["0"] * 96 + list(map(str, range(130))) + ["129"] * 96)
