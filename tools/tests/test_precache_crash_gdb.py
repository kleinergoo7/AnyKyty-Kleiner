from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "precache" / "crash_gdb.py"

SOURCE = r"""
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {
struct Info { uint64_t shader_hash; };
struct Module { Info info; };
struct Stage { Info info; };

__attribute__((noinline)) void CreateComputePipeline(Module& module) {
    std::printf("compute %llx\n", static_cast<unsigned long long>(module.info.shader_hash));
    std::fflush(stdout);
    *static_cast<volatile int*>(nullptr) = 1;
}

__attribute__((noinline)) void CreateGraphicsPipeline(std::array<const Stage*, 4> stages) {
    std::printf("graphics %llx\n", static_cast<unsigned long long>(stages[0]->info.shader_hash));
    std::fflush(stdout);
    *static_cast<volatile int*>(nullptr) = 1;
}
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "exit") == 0) {
        return 7;
    }
    if (argc > 1 && std::strcmp(argv[1], "graphics") == 0) {
        Libs::Graphics::Stage vertex{{0x1111}}, pixel{{0x2222}};
        Libs::Graphics::CreateGraphicsPipeline({&vertex, nullptr, nullptr, &pixel});
    }
    if (argc > 1 && std::strcmp(argv[1], "plain") == 0) {
        *static_cast<volatile int*>(nullptr) = 1;
    }
    Libs::Graphics::Module module{{0xab12}};
    Libs::Graphics::CreateComputePipeline(module);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("gdb") and shutil.which("g++"), "gdb and g++ are needed")
class CrashGdbTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = tempfile.TemporaryDirectory()
        source = Path(cls.folder.name) / "probe.cpp"
        source.write_text(SOURCE)
        cls.binary = Path(cls.folder.name) / "probe"
        build = subprocess.run(["g++", "-g", "-O0", "-std=c++20", str(source), "-o", str(cls.binary)],
                               capture_output=True, text=True)
        if build.returncode:
            raise unittest.SkipTest(build.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.folder.cleanup()

    def run_probe(self, *arguments):
        env = {key: value for key, value in os.environ.items() if key != "DEBUGINFOD_URLS"}
        return subprocess.run(["gdb", "-q", "-nx", "-batch", "-x", str(SCRIPT), "--args", str(self.binary), *arguments],
                              capture_output=True, text=True, env=env, timeout=120)

    def crash_line(self, result):
        lines = [line for line in result.stdout.splitlines() if line.startswith("[precook-crash]")]
        self.assertEqual(len(lines), 1, result.stdout + result.stderr)
        return lines[0]

    def test_names_the_compute_shader_that_crashes_the_driver(self):
        result = self.run_probe()
        self.assertEqual(result.returncode, 139)
        line = self.crash_line(result)
        self.assertIn("signal=SIGSEGV", line)
        self.assertIn("kind=compute", line)
        self.assertIn("hash=000000000000ab12", line)
        self.assertIn("CreateComputePipeline", line)

    def test_names_the_pixel_shader_and_every_stage_of_a_graphics_pipeline(self):
        result = self.run_probe("graphics")
        self.assertEqual(result.returncode, 139)
        line = self.crash_line(result)
        self.assertIn("kind=graphics", line)
        self.assertIn("hash=0000000000002222", line)
        self.assertIn("stages=vs:0000000000001111,ps:0000000000002222", line)

    def test_a_crash_outside_pipeline_creation_is_reported_without_a_hash(self):
        result = self.run_probe("plain")
        self.assertEqual(result.returncode, 139)
        line = self.crash_line(result)
        self.assertIn("kind=unknown", line)
        self.assertNotIn("hash=", line)

    def test_a_normal_exit_keeps_its_exit_code(self):
        result = self.run_probe("exit")
        self.assertEqual(result.returncode, 7)
        self.assertNotIn("[precook-crash]", result.stdout)


if __name__ == "__main__":
    unittest.main()
