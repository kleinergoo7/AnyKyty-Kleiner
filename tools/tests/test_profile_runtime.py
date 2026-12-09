import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import profile_runtime


STATUS = """\
Name:\tapp.elf
State:\tR (running)
VmPeak:\t 2000000 kB
VmSize:\t 1900000 kB
VmHWM:\t 1800000 kB
VmRSS:\t 1700000 kB
RssAnon:\t 1000000 kB
RssFile:\t 500000 kB
RssShmem:\t 200000 kB
VmSwap:\t 300000 kB
Threads:\t17
"""

MEMINFO = """\
MemTotal:       23938000 kB
MemFree:         1000000 kB
MemAvailable:    8000000 kB
Buffers:          100000 kB
Cached:          4000000 kB
SwapTotal:      28671000 kB
SwapFree:       26000000 kB
Dirty:              2048 kB
Writeback:             0 kB
"""

SMAPS = """\
Rss:             1700000 kB
Pss:             1500000 kB
Shared_Clean:     200000 kB
Shared_Dirty:     100000 kB
Private_Clean:    300000 kB
Private_Dirty:   1100000 kB
Swap:             300000 kB
SwapPss:          250000 kB
"""


TASK_STAT = "1234 (kytyGpu) S 1 1234 1234 0 -1 4194304 100 0 0 0 25 10 0 0 20 0 1 0\n"
TASK_STAT_PARENS = "1235 (kyty (copy) x) R 1 1234 1234 0 -1 4194304 1 0 0 0 3 2 0 0 20 0 1 0\n"


class ParserTests(unittest.TestCase):
    def test_task_stat_keeps_the_thread_name_and_cpu_ticks(self):
        self.assertEqual(profile_runtime.parse_task_stat(TASK_STAT), {"comm": "kytyGpu", "cpu_ticks": 35})
        self.assertEqual(profile_runtime.parse_task_stat(TASK_STAT_PARENS),
                         {"comm": "kyty (copy) x", "cpu_ticks": 5})
        self.assertIsNone(profile_runtime.parse_task_stat("not a stat line"))
        self.assertIsNone(profile_runtime.parse_task_stat("1234 (short) S 1"))

    def test_status_is_converted_to_bytes(self):
        values = profile_runtime.parse_proc_status(STATUS)
        self.assertEqual(values["VmRSS"], 1700000 * 1024)
        self.assertEqual(values["RssAnon"], 1000000 * 1024)
        self.assertEqual(values["VmSwap"], 300000 * 1024)
        self.assertEqual(values["Threads"], 17)

    def test_meminfo_derives_swap_used(self):
        values = profile_runtime.parse_meminfo(MEMINFO)
        self.assertEqual(values["MemAvailable"], 8000000 * 1024)
        self.assertEqual(values["SwapUsed"], (28671000 - 26000000) * 1024)

    def test_smaps_rollup(self):
        values = profile_runtime.parse_smaps_rollup(SMAPS)
        self.assertEqual(values["Pss"], 1500000 * 1024)
        self.assertEqual(values["SwapPss"], 250000 * 1024)

    def test_kyty_mem_line(self):
        line = ("[kyty-mem] reason=minute seconds=60 rss=7488716800 private=7483092992 "
                "malloc=3934413792 heap1=local,357965824,8300728320 pipelines=452 "
                "sample_us=171598")
        parsed = profile_runtime.parse_kyty_mem(line)
        self.assertIsNotNone(parsed)
        assert parsed is not None
        self.assertEqual(parsed["reason"], "minute")
        self.assertEqual(parsed["rss"], 7488716800)
        self.assertEqual(parsed["pipelines"], 452)
        self.assertEqual(parsed["heap1"], "local,357965824,8300728320")
        self.assertIsNone(profile_runtime.parse_kyty_mem("not a memory line"))

    def test_kyty_host_view_summary(self):
        line = ("[kyty-host-view] 0 imports of guest memory (0.0 MiB), 10699 refused; "
                "0 unmapped imports kept")
        parsed = profile_runtime.parse_kyty_host_view(line)
        self.assertEqual(parsed, {"imports": 0, "imported_mib": 0.0, "refused": 10699})
        self.assertIsNone(profile_runtime.parse_kyty_host_view("no summary"))

    def test_startup_events_are_limited_to_interesting_markers(self):
        event = profile_runtime.parse_kyty_startup("[kyty-startup] guest_entry monotonic_ns=1234")
        self.assertEqual(event, {"event": "guest_entry", "monotonic_ns": 1234})
        ignored = profile_runtime.parse_kyty_startup(
            "[kyty-startup] unresolved_module stage=4 program=x reason=unsupported_stage")
        self.assertIsNone(ignored)


class MissingFileTests(unittest.TestCase):
    def test_missing_proc_and_sys_are_safe(self):
        with tempfile.TemporaryDirectory() as root:
            proc = Path(root, "proc")
            sysroot = Path(root, "sys")
            proc.mkdir()
            sysroot.mkdir()
            process = profile_runtime.sample_process(99, str(proc))
            self.assertFalse(process["alive"])
            self.assertNotIn("status", process)
            self.assertEqual(profile_runtime.sample_system(str(proc)), {})
            gpu = profile_runtime.sample_gpu(str(sysroot / "class" / "drm"))
            self.assertEqual(gpu["devices"], [])
            self.assertIsNone(gpu["vram_used"])
            cpu = profile_runtime.sample_cpu_temps(str(sysroot))
            self.assertIsNone(cpu["max"])

    def test_summary_splits_on_guest_entry(self):
        samples = [
            {
                "wall_time": 1.0, "elapsed": 0.0, "pid": 1, "phase": "before_guest_entry",
                "process": {"vm_rss": 100}, "system": {"mem_available": 1000},
                "gpu": {}, "cpu_temps": {}, "kyty_mem": None,
                "kyty_events": [{"event": "guest_entry", "wall_time": 1.0}],
            },
            {
                "wall_time": 2.0, "elapsed": 1.0, "pid": 1, "phase": "after_guest_entry",
                "process": {"vm_rss": 400}, "system": {"mem_available": 700},
                "gpu": {}, "cpu_temps": {}, "kyty_mem": {"rss": 400},
                "kyty_events": [],
            },
        ]
        summary = profile_runtime.summarize(samples)
        self.assertEqual(summary["samples"], 2)
        self.assertEqual(summary["metrics"]["proc.vm_rss"]["peak"], 400)
        self.assertEqual(summary["metrics"]["proc.vm_rss"]["median"], 250)
        self.assertEqual(summary["phases"]["before_guest_entry"]["samples"], 1)
        self.assertEqual(summary["phases"]["after_guest_entry"]["metrics"]["proc.vm_rss"]["peak"], 400)
        self.assertEqual(summary["kyty_events"][0]["event"], "guest_entry")


class CliTests(unittest.TestCase):
    def test_cli_writes_jsonl_and_summary_with_fake_roots(self):
        with tempfile.TemporaryDirectory() as root:
            root_path = Path(root)
            proc = root_path / "proc"
            pid_dir = proc / "12345"
            pid_dir.mkdir(parents=True)
            (pid_dir / "status").write_text(STATUS)
            (pid_dir / "smaps_rollup").write_text(SMAPS)
            tasks = pid_dir / "task"
            (tasks / "1234").mkdir(parents=True)
            (tasks / "1234" / "stat").write_text(TASK_STAT)
            (tasks / "1235").mkdir()
            (tasks / "1235" / "stat").write_text(TASK_STAT_PARENS)
            (proc / "meminfo").write_text(MEMINFO)
            sysroot = root_path / "sys"
            sysroot.mkdir()
            out = root_path / "profile.jsonl"
            log = root_path / "run.log"
            log.write_text("[kyty-startup] guest_entry monotonic_ns=42\n"
                           "[kyty-mem] reason=minute seconds=60 rss=1234 pipelines=7 mirror_bound=99\n"
                           "[kyty-host-view] 0 imports of guest memory (0.0 MiB), 10699 refused; x\n")
            script = Path(__file__).resolve().parents[1] / "profile_runtime.py"
            result = subprocess.run(
                [sys.executable, str(script), "--pid", "12345", "--out", str(out),
                 "--seconds", "0.15", "--interval", "0.05", "--log", str(log),
                 "--proc-root", str(proc), "--sys-root", str(sysroot)],
                capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            lines = out.read_text().splitlines()
            self.assertGreaterEqual(len(lines), 1)
            first = json.loads(lines[0])
            self.assertEqual(first["pid"], 12345)
            self.assertEqual(first["process"]["vm_rss"], 1700000 * 1024)
            self.assertEqual(first["system"]["swap_used"], (28671000 - 26000000) * 1024)
            self.assertEqual(first["phase"], "after_guest_entry")
            self.assertEqual(first["kyty_mem"]["rss"], 1234)
            self.assertEqual(first["kyty_host_view"]["refused"], 10699)
            clock = float(os.sysconf("SC_CLK_TCK"))
            self.assertAlmostEqual(first["threads"]["kytyGpu"]["cpu_s"], 35 / clock)
            self.assertEqual(first["threads"]["kytyGpu"]["n"], 1)
            self.assertAlmostEqual(first["threads"]["kyty (copy) x"]["cpu_s"], 5 / clock)
            summary = json.loads(out.with_suffix(out.suffix + ".summary.json").read_text())
            self.assertEqual(summary["metrics"]["kyty.mirror_bound"]["peak"], 99)
            self.assertEqual(summary["metrics"]["host_view.refused"]["peak"], 10699)
            self.assertAlmostEqual(summary["metrics"]["thread.kytyGpu.cpu_s"]["last"], 35 / clock)
            self.assertIn("thread CPU (delta over the samples", result.stdout)
            self.assertGreaterEqual(summary["samples"], 1)
            self.assertIn("proc.vm_rss", summary["metrics"])
            self.assertIn("peak", result.stdout)


if __name__ == "__main__":
    unittest.main()
