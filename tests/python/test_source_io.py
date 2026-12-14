from __future__ import annotations

import errno
import os
import sys
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from _support import WorkspaceTest
from syntwine import BuildOptions, DecodeError, Document, Source, SourceError


class SourceIOTests(WorkspaceTest):
    def test_utf8_crossing_read_boundaries(self) -> None:
        path = self.workspace / "large"
        source = Source(path)
        half = 1 << 19
        for split in (1, 2, 3):
            prefix = b"x" * (half - split)
            suffix = b"\0" * (half - 4 + split)
            valid = prefix + "😸".encode() + suffix
            path.write_bytes(valid)
            result = source.as_text().generate()
            self.assertEqual(result.bytes, valid)
            self.assertEqual(result.usage.characters, len(valid) - 3)
            # Every byte lands inside a plausible scalar or a continuation
            # run. Only checking the reassembled seam catches U+110000.
            invalid = prefix + b"\xf4\x90\x80\x80" + suffix
            path.write_bytes(invalid)
            raw = source.generate()
            self.assertEqual(raw.bytes, invalid)
            self.assertIsNone(raw.usage.characters)
            with self.assertRaises(DecodeError):
                source.as_text().generate()

    def test_retained_snapshot_and_ordered_rereads(self) -> None:
        path = self.workspace / "说明.md"
        source = Source(path)
        first = ("a" * 2047 + "😸界").encode() * 783
        second = b"\0\xff" * 8193
        graph = Document("raw").append(
            source.tap(lambda _: path.write_bytes(second)), source
        )
        path.write_bytes(first)
        saved = source.as_md().generate()
        self.assertEqual(graph.generate().bytes, first + first)
        self.assertEqual(source.generate().bytes, second)
        path.write_bytes(first)
        uncached = graph.generate(options=BuildOptions(cache="none"))
        self.assertEqual(uncached.bytes, first + second)
        self.assertEqual(uncached.sources, [str(path)])
        self.assertIsNone(uncached.usage.characters)
        path.unlink()
        self.assertEqual(saved.value.source, first.decode())
        self.assertEqual(saved.bytes, first)
        self.assertEqual(saved.usage.characters, len(first.decode()))

    def test_open_error_records_the_path_and_recovers(self) -> None:
        path = self.workspace / "empty"
        source = Source(path)
        with self.assertRaisesRegex(SourceError, "cannot open source") as failure:
            source.generate()
        self.assertEqual(failure.exception.location, str(path))
        self.assertEqual(failure.exception.operation, "source.read")
        for content in (b"", b"x", b"\r\n\x1a" * 21846, b"\0" * 16384):
            path.write_bytes(content)
            self.assertEqual(source.generate().bytes, content)

    @unittest.skipUnless(os.name == "posix", "POSIX byte paths")
    def test_posix_filename_round_trip_follows_the_filesystem(self) -> None:
        payload = b"\0c\xff"
        for raw in (b"name-\xc3\xbf", b"name-\xff"):
            path = self.workspace / os.fsdecode(raw)
            source = Source(path)
            try:
                path.write_bytes(payload)
            except OSError as error:
                # APFS requires well-formed UTF-8 even for a POSIX byte path.
                if error.errno != errno.EILSEQ or raw != b"name-\xff":
                    raise
                with self.assertRaises(SourceError) as failure:
                    source.generate()
                self.assertEqual(failure.exception.operation, "source.read")
                self.assertEqual(
                    failure.exception.location,
                    str(path).encode("utf-8", "backslashreplace").decode(),
                )
                continue
            result = source.generate()
            self.assertEqual(result.bytes, payload)
            self.assertEqual(result.sources, [str(path)])

    @unittest.skipUnless(
        sys.platform == "linux" and Path("/proc/self/fd").is_dir(), "procfs"
    )
    def test_size_zero_and_short_reads_until_pipe_eof(self) -> None:
        path = Path("/proc/self/cmdline")
        self.assertEqual(Source(path).generate().bytes, path.read_bytes())
        data = bytes(range(256)) * 1093
        read_fd, write_fd = os.pipe()

        def produce() -> None:
            with os.fdopen(write_fd, "wb") as stream:
                for pos in range(0, len(data), 1019):
                    stream.write(data[pos : pos + 1019])
                    stream.flush()

        with ThreadPoolExecutor(max_workers=1) as pool:
            sending = pool.submit(produce)
            try:
                result = Source(f"/proc/self/fd/{read_fd}").generate()
            finally:
                os.close(read_fd)
            sending.result()
        self.assertEqual(result.bytes, data)
        self.assertEqual(result.usage.bytes, len(data))
