from __future__ import annotations

import weakref
from concurrent.futures import ThreadPoolExecutor
from threading import Barrier
from typing import Literal, cast
from unittest.mock import patch

from _support import WorkspaceTest
from syntwine import (
    MD,
    Budget,
    BudgetExceeded,
    BuildOptions,
    CycleError,
    Document,
    EncodingError,
    EvaluationLimit,
    OperationError,
    Source,
    Text,
    Usage,
    telemetry,
)
from syntwine.telemetry import MemorySink, TelemetryConfig
from syntwine.typing import BuildContext

LINES = ("  Release", "café", "日本語", "😸", "\0", "version 2", "OK", "end\n")
BODY = "\n\n".join(LINES).strip()


def notice() -> Document:
    return Document().append(*(Text(line).format() for line in LINES)).strip()


class BuildReuseTests(WorkspaceTest):
    def test_registered_methods_and_result_properties_follow_replacement(self) -> None:
        doc = notice()
        saved = doc.generate
        first = saved()
        replacement = Document().append("new").generate()
        self.assertEqual(doc.generate().bytes, BODY.encode())
        with patch.object(Source, "generate", lambda _: replacement):
            self.assertIs(doc.generate(), replacement)
            self.assertEqual(saved().bytes, BODY.encode())
        with patch.object(Document, "generate", lambda _: replacement):
            self.assertIs(doc.generate(), replacement)
        with patch.object(type(first), "bytes", property(lambda _: b"override")):
            self.assertEqual(first.bytes, b"override")
            self.assertEqual(doc.generate().bytes, b"override")
        self.assertEqual(doc.generate().bytes, BODY.encode())

    def test_nested_markdown_formatting_and_whitespace_cross_boundaries(self) -> None:
        title = Text("# {what}").format(what=Text("版本 😸"))
        row = Document(separator="").append("  ", " 日", "本語", "\t", " ")
        row = row.strip().ensure_prefix("日本").ensure_suffix("本語")
        block = Document("md").append(title, row.wrap("[", "]")).ensure_suffix("\n")
        page = Document("md", separator="").append(MD("导言\n"), block, block)
        expected = "导言\n" + "# 版本 😸\n\n[日本語]\n" * 2
        self.assertEqual(page.generate().text, expected)
        self.assertEqual(page.generate().bytes, expected.encode())
        self.assertEqual(page.generate().usage.characters, len(expected))
        traced = page.generate(telemetry=TelemetryConfig(enabled=True))
        self.assertEqual(traced.text, expected)
        self.assertIsNotNone(traced.trace)
        self.assertEqual(page.append("!").generate().text, expected + "!")
        self.assertEqual(page.generate().text, expected)

        with self.assertRaises(EncodingError):
            Text("unused").format(Text("\ud800")).generate()

    def test_format_keeps_keyword_snapshots_and_ordered_dependencies(self) -> None:
        pattern = Text("{who} / {0} / {again} / {who} | {k9} {０}")
        first = Text("first")
        title = Text("标题")
        unused = Text("unused")
        fields: dict[str, object] = {"who": title, "again": title}
        fields.update({f"k{i}": i for i in range(10)})
        # A Unicode decimal field selects the positional argument even
        # when the same spelling occurs in the keyword dictionary.
        fields["０"] = unused
        page = pattern.format(first, **fields)
        fields.clear()
        declared = page.inspect()["nodes"][0]["dependencies"]
        self.assertEqual(
            declared,
            [part.inspect()["root"] for part in (pattern, first, title, title, unused)],
        )
        expected = "标题 / first / 标题 / 标题 | 9 first"
        self.assertEqual(page.generate().text, expected)
        self.assertEqual(
            page.generate(telemetry=TelemetryConfig(enabled=True)).text, expected
        )

    def test_literal_fields_cross_integer_limits_and_text_edits(self) -> None:
        counts = [0, -17, -(2**63), 2**63 - 1]
        item = Text(" {n} | {} | {} | {end} ")
        doc = Document(separator=";").extend(
            item.format(i % 2 == 0, None, n=n, end=Text("章"))
            for i, n in enumerate(counts)
        )
        doc = doc.strip().ensure_prefix("0 | True").wrap("【", "】")
        rendered = ";".join(
            f" {n} | {i % 2 == 0} | None | 章 " for i, n in enumerate(counts)
        ).strip()
        expected = f"【{rendered}】"
        for observed in (
            doc.generate(),
            doc.generate(),
            doc.generate(telemetry=TelemetryConfig(enabled=True)),
        ):
            self.assertEqual(observed.text, expected)
            self.assertEqual(observed.usage.characters, len(expected))
        for large in (2**63, 2**250, -(2**150)):
            self.assertEqual(Text("{}").format(large).generate().text, str(large))

        class Revision(int):
            def __format__(self, spec: str) -> str:
                return f"revision {revision}"

        label = Text("{}").format(Revision(1))
        for revision in ["A", "B"]:
            self.assertEqual(label.generate().text, f"revision {revision}")

    def test_reentrant_usage_release_keeps_the_replacement_view(self) -> None:
        artifact = notice().generate()
        held: list[Usage] = []
        usage = artifact.usage
        ref = weakref.ref(usage, lambda _: held.append(artifact.usage))
        del usage
        self.assertIsNone(ref())
        self.assertIs(held[0], artifact.usage)
        self.assertEqual(held[0].characters, len(BODY))

    def test_late_section_preserves_the_active_call_and_shared_parts(self) -> None:
        rows = [str(i) for i in range(1024)]
        seen: list[str] = []
        loop = False

        def record(value: str) -> str:
            seen.append(value)
            return value

        def choose(_: str) -> Document:
            return section.append(selection) if loop else section

        parts = [Text(row).map(record) for row in rows]
        section = Document(separator="|").extend(parts)
        selection = Text("index").bind(choose)
        doc = Document(separator=":").append(parts[0], selection, selection)
        nodes = {
            entry["node_id"]
            for graph in (doc, section)
            for entry in graph.inspect()["nodes"]
        }
        rendered = "|".join(rows)
        exact = BuildOptions(max_nodes=len(nodes))
        self.assertEqual(doc.generate(options=exact).text, f"0:{rendered}:{rendered}")
        self.assertEqual(seen, rows)
        with self.assertRaises(EvaluationLimit):
            doc.generate(options=BuildOptions(max_nodes=len(nodes) - 1))
        seen.clear()
        doc.generate(options=BuildOptions(cache="none", max_nodes=len(nodes)))
        self.assertEqual(seen, ["0", *rows, *rows])
        loop = True
        with self.assertRaises(CycleError) as failure:
            selection.generate()
        path = failure.exception.dependency_path
        self.assertEqual(path[0]["node_id"], path[-1]["node_id"])

    def test_build_policy_is_resolved_once_even_when_a_limit_fails(self) -> None:
        class Policy[T]:
            def __init__(self, first: T, following: T) -> None:
                self.versions = first, following
                self.updated = False

            def __getattr__(self, name: str) -> object:
                current = self.versions[self.updated]
                self.updated = True
                return getattr(current, name)

        def policy[T](first: T, following: T) -> T:
            return cast(T, Policy(first, following))

        doc = notice()
        self.assertEqual(doc.generate().text, BODY)
        with self.assertRaises(BudgetExceeded):
            doc.generate(budget=policy(Budget(bytes=0), Budget()))
        with self.assertRaises(EvaluationLimit):
            doc.generate(options=policy(BuildOptions(max_nodes=1), BuildOptions()))
        config = policy(TelemetryConfig(enabled=True), TelemetryConfig(enabled=False))
        self.assertIsNotNone(doc.generate(telemetry=config).trace)

    def test_registered_builder_releases_its_graph_and_preserves_delivery(self) -> None:
        doc = notice()
        callback = weakref.WeakMethod(doc.generate)
        proxy = weakref.proxy(doc)
        self.assertEqual(Source.generate(proxy).text, BODY)
        build = callback()
        assert build is not None
        artifact = build()
        del doc, build
        self.assertIsNone(callback())
        self.assertEqual(artifact.text, BODY)
        self.assertEqual(artifact.usage.bytes, len(BODY.encode()))

    def test_artifacts_and_usage_belong_to_one_call(self) -> None:
        doc = notice()
        generate = doc.generate
        first = generate()
        usage = first.usage
        kept = weakref.ref(first)
        other = Source.generate(doc)
        self.assertIsNot(first, other)
        self.assertIsNot(usage, other.usage)
        self.assertIs(first.usage, usage)
        self.assertEqual(first.value, BODY.encode())
        self.assertEqual(other.bytes, first.bytes)
        self.assertIsNot(other.sources, other.sources)
        self.assertRaises(AttributeError, setattr, usage, "bytes", 0)
        self.assertRaises(AttributeError, setattr, first, "value", b"changed")
        del doc, first
        self.assertEqual(usage.characters, len(BODY))
        self.assertEqual(usage.bytes, len(BODY.encode()))
        self.assertIsNone(usage.tokens)
        del usage
        self.assertIsNone(kept())
        self.assertEqual(generate().text, BODY)

    def test_limits_and_diagnostics_use_the_declared_graph_after_warmup(self) -> None:
        doc = notice()
        graph = doc.inspect()
        self.assertEqual(doc.generate().text, BODY)
        nodes = {node["node_id"]: node for node in graph["nodes"]}
        root = graph["root"]
        parts = nodes[root]["dependencies"]
        for options, label in (
            (BuildOptions(max_nodes=len(nodes) - 1), parts[-1]),
            (BuildOptions(max_depth=2), parts[0]),
        ):
            with self.assertRaises(EvaluationLimit) as failure:
                doc.generate(options=options)
            self.assertEqual(
                [item["node_id"] for item in failure.exception.dependency_path],
                [root, label, *nodes[label]["dependencies"]],
            )
        exact = BuildOptions(max_depth=3, max_nodes=len(nodes))
        result = doc.generate(options=exact, telemetry=TelemetryConfig(enabled=True))
        assert result.trace is not None
        self.assertEqual(
            {
                s["node_id"]
                for s in result.trace["spans"]
                if s["name"] == "node.evaluate"
            },
            set(nodes),
        )
        self.assertEqual(result.text, BODY)
        self.assertEqual(doc.explain(), graph)

    def test_format_protocol_and_unused_operands_remain_live(self) -> None:
        events: list[str] = []
        status = "open"

        class Status(str):
            def __format__(self, spec: str) -> str:
                events.append(spec)
                if status == "closed":
                    raise LookupError(status)
                return status

        caption = Text("notice").format(Text("argument").tap(events.append))
        field = Text("{{{0:>4}}}").format(Status("placeholder"))
        doc = Document(separator="/").append(caption, field, field).strip()
        self.assertEqual(events, [])
        self.assertEqual(doc.generate().text, "notice/{open}/{open}")
        status = "closed"
        with self.assertRaises(OperationError) as failure:
            doc.generate()
        self.assertIsInstance(failure.exception.cause, LookupError)
        status = "updated"
        self.assertEqual(doc.generate().text, "notice/{updated}/{updated}")
        self.assertEqual(
            events, ["argument", ">4", ">4", "argument", ">4", "argument", ">4", ">4"]
        )

    def test_warm_document_still_rejects_reentrant_generation(self) -> None:
        doc = notice()
        self.assertEqual(doc.generate().text, BODY)
        nested = Text("trigger").map(lambda _: doc.generate().text)
        with self.assertRaises(OperationError) as failure:
            nested.generate()
        self.assertIsInstance(failure.exception.cause, OperationError)
        self.assertEqual(doc.generate().text, BODY)

    def test_republish_with_a_new_context_file_and_inner_budget(self) -> None:
        path, target = self.workspace / "input", self.workspace / "published"
        calls: list[str] = []

        def audience(ctx: BuildContext) -> Text:
            name = str(ctx["audience"])
            calls.append(name)
            return Text(name)

        name = Source.defer(audience)
        inner = Document().append(Source(path).as_text()).budget(Budget(bytes=6))
        line = Text("{who}: {body}").format(who=name, body=inner.as_text())
        doc = Document(separator="|").append(notice(), line, name).strip()
        self.assertEqual(calls, [])
        context = {"audience": ""}
        cache: Literal["session", "none"]
        for cache in ("session", "none"):
            opts = BuildOptions(cache=cache)
            for user, data in (("Ann", "before"), ("Bao", "世界")):
                calls.clear()
                context["audience"] = user
                path.write_bytes(data.encode())
                artifact = doc.write(target, context=context, options=opts)
                expected = f"{BODY}|{user}: {data}|{user}".encode()
                self.assertEqual(artifact.bytes, expected)
                self.assertEqual(target.read_bytes(), expected)
                self.assertEqual(artifact.sources, [str(path)])
                self.assertEqual(calls, [user] * (1 if cache == "session" else 2))
                path.write_bytes(b"toolong")
                with self.assertRaises(BudgetExceeded) as failure:
                    doc.write(target, context=context, options=opts)
                self.assertEqual(failure.exception.actual, 7)
                self.assertEqual(target.read_bytes(), expected)

    def test_warm_graph_respects_telemetry_in_each_thread(self) -> None:
        doc = notice()
        off = TelemetryConfig(enabled=False)
        sink = MemorySink(capacity=4096)
        on = TelemetryConfig(enabled=True, sink=sink)
        self.addCleanup(telemetry.configure, off)
        telemetry.configure(off)
        self.assertIsNone(doc.generate().trace)
        barrier = Barrier(4, timeout=30)

        def build(enabled: bool) -> str:
            with telemetry.use(on if enabled else off):
                barrier.wait()
                local = doc.generate()
                explicit = doc.generate(telemetry=off if enabled else on)
            self.assertEqual(local.bytes, explicit.bytes)
            self.assertEqual(local.text, BODY)
            traced, silent = (local, explicit) if enabled else (explicit, local)
            self.assertIsNone(silent.trace)
            assert traced.trace is not None
            return traced.trace["build_id"]

        with ThreadPoolExecutor(max_workers=4) as pool:
            ids = set(pool.map(build, [True, False, True, False]))
        self.assertEqual(len(ids), 4)
        self.assertEqual({trace["build_id"] for trace in sink.records}, ids)
        self.assertIsNone(doc.generate().trace)
        telemetry.configure(on)
        self.assertIsNotNone(doc.generate().trace)
        with telemetry.use(off):
            self.assertIsNone(doc.generate().trace)
        telemetry.configure(off)
        self.assertIsNone(doc.generate().trace)
