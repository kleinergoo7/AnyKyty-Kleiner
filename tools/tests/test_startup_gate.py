from pathlib import Path
import contextlib
import io
import os
import stat
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "precache"))

from startup_gate import main, private_cache, summarize


LOADED = "Vulkan pipeline cache: loaded 4295.10 MB from _PipelineCache/T.bin"
IDLE = "Pipeline manifest: idle at 12.0 s: 0 modules compiled (0 ms), 10 compiled already"
COMPILE = "[kyty-pipeline-compile] kind={} cs=0123456789abcdef words=60000 file=- binary=absent cache=miss ms=9.0 result=Success saved=1"


@unittest.skipIf(os.name == "nt", "the fake replay tool is a shell script")
class StartupGateTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def source(self):
        shared = self.root / "shared"
        binaries = self.root / "binaries"
        cache = self.root / "cache"
        for path in (shared, binaries, cache):
            path.mkdir()
        (shared / "T_1.shared.kpm").write_text("manifest")
        (binaries / "a-b.bin").write_bytes(b"binary")
        (cache / "T.bin").write_bytes(b"driver")
        (cache / "T.shaders").write_bytes(b"store")
        os.symlink(shared / "T_1.shared.kpm", cache / "T_1.shared.kpm")
        os.symlink(binaries, cache / "T_1.compute-v1")
        nvcache = self.root / "nvcache"
        (nvcache / "GLCache").mkdir(parents=True)
        (nvcache / "GLCache" / "T0.toc").write_bytes(b"toc")
        return cache, nvcache

    def tool(self, *lines, code=0):
        tool = self.root / "tool"
        tool.mkdir(exist_ok=True)
        script = tool / "kyty_precache"
        body = "".join(f"echo '{line}'\n" for line in lines)
        script.write_text(f"#!/bin/sh\ntest -d \"$1/_PipelineCache/T_1.compute-v1\" || exit 9\n{body}exit {code}\n")
        script.chmod(script.stat().st_mode | stat.S_IEXEC)
        return tool

    def run_gate(self, tool, cache, nvcache):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = main(["--tool", str(tool), "--cache", str(cache), "--nvcache", str(nvcache), "--work",
                         str(self.root / "work"), "--title", "T", "--version", "1", "--app-name", "App"])
        return code, out.getvalue()

    def test_private_copy_leaves_the_source_alone(self):
        cache, _ = self.source()
        target = self.root / "copy"
        self.assertEqual(private_cache(cache, target), 1)
        compute = target / "T_1.compute-v1"
        self.assertTrue(compute.is_dir() and not compute.is_symlink())
        self.assertEqual(os.stat(compute / "a-b.bin").st_ino, os.stat(self.root / "binaries" / "a-b.bin").st_ino)
        self.assertEqual(os.stat(target / "T.bin").st_ino, os.stat(cache / "T.bin").st_ino)
        self.assertNotEqual(os.stat(target / "T.shaders").st_ino, os.stat(cache / "T.shaders").st_ino)
        self.assertTrue((target / "T_1.shared.kpm").is_symlink())
        (compute / "new.bin").write_bytes(b"new")
        self.assertFalse((self.root / "binaries" / "new.bin").exists())

    def test_summary_counts_compilations_and_refusals(self):
        log = self.root / "log.txt"
        log.write_text("\n".join([LOADED, COMPILE.format("compute"), COMPILE.format("graphics"),
                                  COMPILE.format("compute"), "[kyty-pipeline-binary] refused kind=compute",
                                  "Vulkan pipeline cache: save failed (Success, 1.00 MB)", IDLE]) + "\n")
        summary = summarize(log)
        self.assertEqual(summary["compiles"], {"compute": 2, "graphics": 1})
        self.assertEqual(summary["refused"], 1)
        self.assertEqual(summary["save_failed"], 1)
        self.assertEqual(summary["loaded_mb"], 4295.10)
        self.assertEqual(summary["idle"], IDLE)

    def test_gate_passes_without_compilations(self):
        cache, nvcache = self.source()
        code, out = self.run_gate(self.tool(LOADED, IDLE), cache, nvcache)
        self.assertEqual(code, 0, out)
        self.assertIn("startup gate: PASS", out)
        self.assertTrue((self.root / "work" / "nvcache" / "GLCache" / "T0.toc").is_file())

    def test_gate_fails_on_a_compilation(self):
        cache, nvcache = self.source()
        code, out = self.run_gate(self.tool(LOADED, COMPILE.format("graphics"), IDLE), cache, nvcache)
        self.assertEqual(code, 1)
        self.assertIn("driver compilations 1 (graphics 1)", out)

    def test_gate_fails_without_a_loaded_cache(self):
        cache, nvcache = self.source()
        code, out = self.run_gate(self.tool("Vulkan pipeline cache: invalidating x (invalid file size)", IDLE),
                                  cache, nvcache)
        self.assertEqual(code, 1)
        self.assertIn("cache invalidated 1", out)


if __name__ == "__main__":
    unittest.main()
