"""Crash-report helpers, launcher crash message and probe log integration tests.

Run: python tools/test_crash_report.py
The optional C-report checks run when gow3_pc/out/crash-report-test(.exe) is built.
"""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "launcher"))
import crash_report  # noqa: E402


def _load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


launcher = _load("uncharted_launcher_crash_tests", ROOT / "launcher" / "uncharted_launcher.pyw")


class CrashReportHelperTests(unittest.TestCase):
    def test_artifacts_returns_only_new_reports_and_dumps(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            old_report = folder / "crash-20260101-000000-1.txt"
            old_dump = folder / "crash-20260101-000000-1.dmp"
            old_report.write_text("old", encoding="utf-8")
            old_dump.write_bytes(b"MDMP")
            before = {path.name for path in folder.iterdir()}
            new_report = folder / "crash-20261221-120000-2.txt"
            new_dump = folder / "crash-20261221-120000-2.dmp"
            new_report.write_text("new", encoding="utf-8")
            new_dump.write_bytes(b"MDMP")
            (folder / "notes.txt").write_text("unrelated", encoding="utf-8")
            reports, dumps = crash_report.artifacts(folder, before)
            self.assertEqual(reports, [new_report])
            self.assertEqual(dumps, [new_dump])
            self.assertEqual(crash_report.artifacts(folder / "missing", before), ([], []))

    def test_prune_keeps_newest_reports_and_dumps(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            reports, dumps = [], []
            for index in range(14):
                report = folder / f"crash-20261221-1200{index:02d}-{index}.txt"
                dump = folder / f"crash-20261221-1200{index:02d}-{index}.dmp"
                report.write_text(str(index), encoding="utf-8")
                dump.write_bytes(b"x")
                stamp = time.time() - 1000 + index
                os.utime(report, (stamp, stamp))
                os.utime(dump, (stamp, stamp))
                reports.append(report)
                dumps.append(dump)
            (folder / "hang-20261221.txt").write_text("keep", encoding="utf-8")
            removed = crash_report.prune(folder)
            self.assertEqual(sorted(path.name for path in folder.glob("crash-*.txt")),
                             sorted(path.name for path in reports[-crash_report.KEEP_REPORTS:]))
            self.assertEqual(sorted(path.name for path in folder.glob("crash-*.dmp")),
                             sorted(path.name for path in dumps[-crash_report.KEEP_DUMPS:]))
            self.assertTrue((folder / "hang-20261221.txt").exists())
            self.assertEqual(len(removed), (14 - crash_report.KEEP_REPORTS) +
                             (14 - crash_report.KEEP_DUMPS))

    def test_log_lines_and_append_log(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "boot.log"
            log.write_bytes(b"existing line\n")
            reports = [Path(tmp) / "crash-1.txt"]
            dumps = [Path(tmp) / "crash-1.dmp"]
            self.assertEqual(crash_report.log_lines(reports, dumps),
                             [f"Crash reporter: report {reports[0]}",
                              f"Crash reporter: dump {dumps[0]}"])
            crash_report.append_log(log, reports, dumps)
            text = log.read_text(encoding="utf-8")
            self.assertIn("existing line", text)
            self.assertIn(f"Crash reporter: report {reports[0]}", text)
            self.assertIn(f"Crash reporter: dump {dumps[0]}", text)
            before = log.read_bytes()
            crash_report.append_log(log, [], [])
            self.assertEqual(log.read_bytes(), before)


class LauncherCrashReasonTests(unittest.TestCase):
    class Fake:
        def __init__(self, log):
            self.log = log
            self.started_at = 0

        def latest_log(self):
            return self.log

    def reason_for(self, text):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "boot.log"
            log.write_text(text, encoding="utf-8")
            return launcher.Launcher.crash_reason(self.Fake(log))

    def test_fault_with_crash_report_and_dump(self):
        reason = self.reason_for(
            "Fault: read access to 0000000000000020 at guest offset 0x616aa0 (thread 42)\n"
            "  rax=0000000000000000 rbx=0000000000000000\n"
            "  host #0 gow3-probe.exe+0x1234\n"
            "  #0 guest offset 0x616aa0\n"
            "Crash report: C:\\port\\analysis\\uncharted\\crashes\\crash-20261221-120000-42.txt\n"
            "Crash dump: C:\\port\\analysis\\uncharted\\crashes\\crash-20261221-120000-42.dmp\n")
        self.assertIn("The game crashed. A crash report was saved:", reason)
        self.assertIn("crash-20261221-120000-42.txt", reason)
        self.assertIn("crash-20261221-120000-42.dmp", reason)
        self.assertIn("Fault: read access", reason)
        self.assertIn("host #0 gow3-probe.exe+0x1234", reason)
        self.assertIn("Please attach the crash report and crash dump", reason)

    def test_probe_appended_lines_surface_graphics_failure(self):
        reason = self.reason_for(
            "GPU fault (eErrorDeviceLost): Device lost\n"
            "STOP: GPU library assertion failed (see GPU log above)\n"
            "Crash reporter: report C:\\port\\analysis\\uncharted\\crashes\\crash-1.txt\n"
            "Crash reporter: dump C:\\port\\analysis\\uncharted\\crashes\\crash-1.dmp\n")
        self.assertIn("The game crashed. A crash report was saved:", reason)
        self.assertIn("crash-1.txt", reason)
        self.assertIn("Crash dump: C:\\port\\analysis\\uncharted\\crashes\\crash-1.dmp", reason)
        self.assertIn("STOP: GPU library assertion failed", reason)

    def test_unwritten_dump_is_not_reported_as_a_file(self):
        reason = self.reason_for(
            "Crash report: C:\\port\\analysis\\uncharted\\crashes\\crash-2.txt\n"
            "Crash dump: not written (timed out)\n")
        self.assertIn("crash-2.txt", reason)
        self.assertNotIn("not written", reason)
        self.assertNotIn("and crash dump", reason)

    def test_failed_report_line_is_not_treated_as_a_path(self):
        reason = self.reason_for("Crash report: could not create a report file\nSTOP: something failed\n")
        self.assertNotIn("A crash report was saved", reason or "")
        self.assertIn("STOP: something failed", reason or "")

    def test_hang_report_keeps_priority(self):
        reason = self.reason_for(
            "Crash report: C:\\tmp\\crash-3.txt\n"
            "Hang watchdog: the game froze; report C:\\tmp\\hang-3.txt\n")
        self.assertTrue(reason.startswith("The game froze."))
        self.assertIn("hang-3.txt", reason)

    def test_fault_without_report_keeps_old_behavior(self):
        reason = self.reason_for(
            "Fault: write access to 0000000000000000 at gow3-probe.exe+0x100 (thread 7)\n"
            "  rax=0000000000000001\n"
            "  host #0 gow3-probe.exe+0x100\n")
        self.assertIn("Fault: write access", reason)
        self.assertIn("Please attach boot.log", reason)
        self.assertIsNone(self.reason_for("Nothing to report\n"))


def _c_test_binary():
    for name in ("crash-report-test.exe", "crash-report-test"):
        candidate = ROOT / "gow3_pc" / "out" / name
        if candidate.exists():
            return candidate
    return None


@unittest.skipUnless(_c_test_binary(), "build gow3_pc target crash-report-test first")
class CrashReporterBinaryTests(unittest.TestCase):
    def run_binary(self, *args, env=None):
        binary = _c_test_binary()
        return subprocess.run([str(binary), *args], capture_output=True, text=True, timeout=60,
                              cwd=binary.parent, env=env)

    def test_opt_out_writes_nothing(self):
        binary = _c_test_binary()
        with tempfile.TemporaryDirectory(dir=binary.parent) as tmp:
            folder = Path(tmp) / "disabled"
            result = self.run_binary("--optout", str(folder))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse(folder.exists())

    def test_graphics_failure_report(self):
        binary = _c_test_binary()
        with tempfile.TemporaryDirectory(dir=binary.parent) as tmp:
            folder = Path(tmp) / "graphics"
            result = self.run_binary("--graphics", str(folder))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("Crash report graphics tests passed", result.stdout)
            # the --graphics mode removes its own folder after checking; its output names it
            self.assertIn("Crash report:", result.stderr)


if __name__ == "__main__":
    unittest.main()
