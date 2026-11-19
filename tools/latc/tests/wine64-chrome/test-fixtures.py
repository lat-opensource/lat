#!/usr/bin/env python3
"""Self-tests for the graphical Chrome fixture and its native-screen gate."""

import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import threading
import unittest
from urllib.error import HTTPError
from urllib.request import urlopen


def load(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


checker = load("check-window")
fixture = load("fixture-server")
execution = load("verify-execution")
jit = load("summarize-jit")


class RestoreTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("node"), "Node.js is required for action-driver tests")
    def test_dismissal_states(self):
        subprocess.run(["node", str(Path(__file__).with_name("test-restore.js"))],
                       check=True, timeout=10)

    @unittest.skipUnless(shutil.which("node"), "Node.js is required for action-driver tests")
    def test_flat_cdp_sessions(self):
        subprocess.run(["node", str(Path(__file__).with_name("test-cdp.js"))],
                       check=True, timeout=10)


def make_image(bits=24, order=0, padding=0, rows=16, colors=checker.COLORS, alpha=0):
    width, height = 64, 32
    step = bits // 8
    stride = width * step + padding
    header = [100, 7, 2, 24, width, height, 0, order, 32, 0, 32,
              bits, stride, 4, 0xff0000, 0xff00, 0xff, 8, 256, 0,
              width, height, 0, 0, 0]
    data = bytearray(stride * height)
    for y in range(4, 4 + rows):
        for index, color in enumerate(colors):
            value = color | (alpha << 24 if bits == 32 else 0)
            pixel = value.to_bytes(step, "little" if order == 0 else "big")
            start = y * stride + (4 + index * 16) * step
            data[start:start + 16 * step] = pixel * 16
    return struct.pack(">25I", *header) + data


class WindowTest(unittest.TestCase):
    def test_pixel_layouts(self):
        for bits in (24, 32):
            for order in (0, 1):
                with self.subTest(bits=bits, order=order):
                    self.assertEqual(checker.find_markers(make_image(bits, order)), (4, 4))

    def test_padded_rows(self):
        self.assertEqual(checker.find_markers(make_image(padding=64)), (4, 4))

    def test_unused_32_bit_component(self):
        for order in (0, 1):
            self.assertEqual(checker.find_markers(make_image(32, order, alpha=255)), (4, 4))

    def test_wrong_color_order(self):
        self.assertIsNone(checker.find_markers(make_image(colors=checker.COLORS[::-1])))

    def test_black_window(self):
        self.assertIsNone(checker.find_markers(make_image(colors=(0, 0, 0))))

    def test_one_scanline_is_not_enough(self):
        self.assertIsNone(checker.find_markers(make_image(rows=1)))

    def test_truncated(self):
        for data in (b"", make_image()[:-1]):
            with self.assertRaises(ValueError):
                checker.find_markers(data)


class ServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = fixture.ThreadingHTTPServer(("127.0.0.1", 0), fixture.Handler)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.base = f"http://127.0.0.1:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join()

    def test_page_and_tab(self):
        for path, body in (("/", fixture.PAGE), ("/?nav=1", fixture.PAGE), ("/tab", fixture.TAB)):
            with urlopen(self.base + path, timeout=2) as response:
                self.assertEqual(response.read(), body)
                self.assertEqual(response.headers["Cache-Control"], "no-store")
        for color in checker.COLORS:
            self.assertIn(f"#{color:06x}".encode(), fixture.PAGE)

    def test_download(self):
        with urlopen(self.base + "/download/fixture.bin", timeout=2) as response:
            data = response.read()
            self.assertEqual(len(data), 90112)
            self.assertEqual(hashlib.sha256(data).hexdigest(),
                             "cba25d705da1703d35df9f1f0490422f60f2489fc5edac84cff60900fd3e4c39")
            self.assertIn("attachment", response.headers["Content-Disposition"])

    def test_unknown_proof_is_rejected(self):
        with self.assertRaises(HTTPError) as error:
            urlopen(self.base + "/proof/unknown", timeout=2)
        self.assertEqual(error.exception.code, 404)


class ExecutionTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix="latc-chrome-execution-")
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        self.image = self.root / "chrome.dll"
        self.image.write_bytes(b"PE test image")
        self.module = self.root / "test-module.so"
        self.module.write_bytes(b"native module test")
        self.state = self.root / "post-action-state/live-state"
        (self.state / "pid-11").mkdir(parents=True)
        (self.state / "process-summary.tsv").write_text("pid\trole\tns_pid\n11\tbrowser\t11\n")
        self.maps = self.state / "pid-11/maps"
        self.maps.write_text(f"1000-2000 r-xp 00000000 00:01 1 {self.module}\n")

    def trace(self, entered=True, returned=True, pc="401400", reverse=False):
        source = execution.digest(self.image)
        data = (f"latx: AOT v2 discovered PE pid=11 source={source} base=0x400000 "
                "mapping=0x401000-0x402000\n").encode()
        boundaries = []
        for name in execution.REQUIRED:
            boundaries.append({"name":name + ":begin","offset":len(data)})
            events = [("entered", entered), ("returned", returned)]
            for kind, enabled in reversed(events) if reverse else events:
                if enabled:
                    data += (f"latx: AOT v2 PE execution {kind} pid=11 pc=0x{pc} "
                             "rsp=0x3000 host=0x1100\n").encode()
            if not entered and not returned:
                data += b"latx: AOT v2 PE lookup registry_state=found\n"
            boundaries.append({"name":name + ":end","offset":len(data)})
        (self.root / "guest.stderr").write_bytes(data)
        (self.root / "execution-phases.jsonl").write_text(
            "".join(json.dumps(row) + "\n" for row in boundaries))

    def test_native_execution(self):
        self.trace()
        report = execution.verify(self.root, self.image, self.module)
        self.assertEqual(set(report["phases"]), set(execution.REQUIRED))
        self.assertTrue(all(row["paired_executions"] == 1 for row in report["phases"].values()))

    def test_lookup_alone_fails(self):
        self.trace(entered=False, returned=False)
        with self.assertRaisesRegex(ValueError, "no paired"):
            execution.verify(self.root, self.image, self.module)

    def test_missing_return_fails(self):
        self.trace(returned=False)
        with self.assertRaisesRegex(ValueError, "no paired"):
            execution.verify(self.root, self.image, self.module)

    def test_return_before_entry_in_phase_fails(self):
        self.trace(reverse=True)
        with self.assertRaisesRegex(ValueError, "no paired"):
            execution.verify(self.root, self.image, self.module)

    def test_background_gpu_alone_fails(self):
        self.trace()
        (self.state / "process-summary.tsv").write_text("pid\trole\tns_pid\n11\tgpu\t11\n")
        with self.assertRaisesRegex(ValueError, "no paired"):
            execution.verify(self.root, self.image, self.module)

    def test_wrong_module_fails(self):
        self.trace()
        self.maps.write_text("1000-2000 r-xp 00000000 00:01 1 /other-module.so\n")
        with self.assertRaisesRegex(ValueError, "no paired"):
            execution.verify(self.root, self.image, self.module)

    def test_same_name_in_another_generation_fails(self):
        self.trace()
        other = self.root / "stale" / self.module.name
        self.maps.write_text(f"1000-2000 r-xp 00000000 00:01 1 {other}\n")
        with self.assertRaisesRegex(ValueError, "no paired"):
            execution.verify(self.root, self.image, self.module)

    def test_outside_guest_mapping_fails(self):
        self.trace(pc="501400")
        with self.assertRaisesRegex(ValueError, "no paired"):
            execution.verify(self.root, self.image, self.module)


class JitSummaryTest(unittest.TestCase):
    def test_publications_not_dispatch_misses(self):
        pe = jit.PREFIX + b"pid=7 pc=0x1010 flags=0x3 kind=pe source=" + b"a" * 64 + b" rva=0x10\n"
        anon = jit.PREFIX + b"pid=8 pc=0x2000 flags=0x3 kind=anonymous source=- rva=0x0\n"
        report = jit.summarize([pe, b"latx: AOT v2 PE miss rva=0x10\n", pe, anon])
        self.assertEqual(report["observed_by_namespace_pid"], {7: {"pe": 2}, 8: {"anonymous": 1}})
        self.assertEqual(report["pe_keys"], [{"source_sha256": "a" * 64, "rva": "0x10",
                                             "flags": "0x3", "published": 2}])

    def test_no_records_fails(self):
        with self.assertRaisesRegex(ValueError, "no JIT publication"):
            jit.summarize([b"latx: AOT v2 PE miss rva=0x10\n"])

    def test_complete_record_after_other_log_text(self):
        event = jit.PREFIX + b"pid=8 pc=0x2000 flags=0x3 kind=anonymous source=- rva=0x0\n"
        report = jit.summarize([b"latx: dispatcher mapping path=/usr/sh" + event,
                                b"are/fonts/file.ttf\n"])
        self.assertEqual(report["observed_by_namespace_pid"], {8: {"anonymous": 1}})
        self.assertEqual(report["records_after_other_log_text"], 1)

    def test_truncated_or_inconsistent_record_fails(self):
        with self.assertRaisesRegex(ValueError, "malformed JIT record"):
            jit.summarize([b"partial log " + jit.PREFIX + b"pid=7 pc=0x1010"])
        with self.assertRaisesRegex(ValueError, "invalid file attribution"):
            jit.summarize([jit.PREFIX + b"pid=7 pc=0x10 flags=0x3 kind=elf source=- rva=0x20\n"])


if __name__ == "__main__":
    unittest.main()
