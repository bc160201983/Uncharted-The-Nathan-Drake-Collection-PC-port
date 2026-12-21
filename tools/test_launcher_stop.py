"""Regression tests for #387: Stop must let the start script remove its temporary game view.

Run: python tools/test_launcher_stop.py
"""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from types import SimpleNamespace
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))


def _load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


probe = _load("probe_uncharted_stop_tests", ROOT / "tools" / "probe_uncharted.py")
launcher = _load("uncharted_launcher_stop_tests", ROOT / "launcher" / "uncharted_launcher.pyw")


class FakeProcess:
    def __init__(self, pid=4242):
        self.pid = pid
        self.waited = []

    def poll(self):
        return None

    def wait(self, timeout=None):
        self.waited.append(timeout)
        return 0


def sleeping_game():
    return subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])


class LauncherStopTests(unittest.TestCase):
    class FakeLauncher:
        stop = launcher.Launcher.stop
        stop_partner = launcher.Launcher.stop_partner
        request_stop = launcher.Launcher.request_stop
        kill_game_tree = launcher.Launcher.kill_game_tree

        def __init__(self, stop_file):
            self.process = FakeProcess(4242)
            self.partner = None
            self.partner_start = None
            self.stop_file = stop_file
            self.stopping = False
            self.stopping_at = None
            self.status = []
            self.set_status = lambda *text: self.status.append(text)

    def test_stop_asks_the_wrapper_instead_of_killing_it(self):
        with tempfile.TemporaryDirectory() as tmp:
            stop_file = Path(tmp) / "stop-game.request"
            fake = self.FakeLauncher(stop_file)
            with mock.patch.object(launcher.subprocess, "run") as run:
                fake.stop()
            self.assertTrue(stop_file.exists())
            run.assert_not_called()
            self.assertTrue(fake.stopping)
            self.assertIsNotNone(fake.stopping_at)
            self.assertIn("temporary files", fake.status[-1][1])

    def test_stop_falls_back_to_taskkill_when_the_request_cannot_be_written(self):
        with tempfile.TemporaryDirectory() as tmp:  # a directory can't be written as a file
            fake = self.FakeLauncher(Path(tmp))
            with mock.patch.object(launcher.subprocess, "run") as run:
                fake.stop()
            run.assert_called_once()
            args = run.call_args[0][0]
            self.assertEqual(args[:3], ["taskkill", "/PID", "4242"])
            self.assertIn("/T", args)
            self.assertIn("/F", args)

    def test_second_local_game_is_also_asked_through_the_same_stop_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            stop_file = Path(tmp) / "stop-game.request"
            fake = self.FakeLauncher(stop_file)
            partner = FakeProcess(99)
            fake.partner = partner
            with mock.patch.object(launcher.subprocess, "run") as run:
                fake.stop_partner()
            self.assertIsNone(fake.partner)
            self.assertIsNone(fake.partner_start)
            self.assertTrue(stop_file.exists())
            run.assert_not_called()
            self.assertEqual(partner.waited, [5])

    def test_partner_that_ignores_its_stop_file_is_ended_the_old_way(self):
        with tempfile.TemporaryDirectory() as tmp:
            stop_file = Path(tmp) / "stop-game.request"
            fake = self.FakeLauncher(stop_file)
            fake.partner = FakeProcess(99)

            def ignore_stop(timeout=None):
                raise subprocess.TimeoutExpired("partner", timeout)

            fake.partner.wait = ignore_stop
            with mock.patch.object(launcher.subprocess, "run") as run:
                fake.stop_partner()
            run.assert_called_once()
            self.assertEqual(run.call_args[0][0][:3], ["taskkill", "/PID", "99"])


class ProbeStopTests(unittest.TestCase):
    def test_stop_request_ends_the_game_process_and_reports_it(self):
        with tempfile.TemporaryDirectory() as tmp:
            stop_file = Path(tmp) / "stop-game.request"
            process = sleeping_game()
            timer = threading.Timer(0.25, lambda: stop_file.write_text("stop", encoding="utf-8"))
            timer.start()
            try:
                start = time.monotonic()
                timed_out, stopped = probe.wait_for_game_exit(process, 0, str(stop_file))
                elapsed = time.monotonic() - start
                process.wait(timeout=5)
            finally:
                timer.cancel()
                if process.poll() is None:
                    process.kill()
                    process.wait()
            self.assertFalse(timed_out)
            self.assertTrue(stopped)
            self.assertLess(elapsed, 10)
            self.assertIsNotNone(process.poll())

    def test_timeout_still_kills_the_game_without_a_stop_request(self):
        with tempfile.TemporaryDirectory() as tmp:
            process = sleeping_game()
            try:
                start = time.monotonic()
                timed_out, stopped = probe.wait_for_game_exit(process, 0.3, str(Path(tmp) / "unused"))
                elapsed = time.monotonic() - start
                process.wait(timeout=5)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
            self.assertTrue(timed_out)
            self.assertFalse(stopped)
            self.assertLess(elapsed, 10)

    def test_natural_exit_is_not_a_stop_or_timeout(self):
        process = subprocess.Popen([sys.executable, "-c", "pass"])
        timed_out, stopped = probe.wait_for_game_exit(process, 0, "")
        process.wait(timeout=5)
        self.assertFalse(timed_out)
        self.assertFalse(stopped)

    def test_stop_cleans_the_view_through_run_onces_finally(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            game, update = tmp / "game", tmp / "update"
            game.mkdir()
            update.mkdir()
            view = tmp / "analysis" / "views" / "game-update-test"
            view.mkdir(parents=True)
            (view / "eboot.bin").write_bytes(b"link stand-in")
            stop_file = tmp / "stop-game.request"
            seen = {}

            def fake_run_game(args, game_read, executable, guest_args, loadexec):
                seen["view"] = game_read
                process = sleeping_game()
                timer = threading.Timer(0.25, lambda: stop_file.write_text("stop", encoding="utf-8"))
                timer.start()
                try:
                    timed_out, stopped = probe.wait_for_game_exit(process, 0, str(stop_file))
                    process.wait(timeout=5)
                finally:
                    timer.cancel()
                    if process.poll() is None:
                        process.kill()
                        process.wait()
                return {"exit_code": process.returncode, "timed_out": timed_out,
                        "stopped_by_launcher": stopped}

            args = SimpleNamespace(game=game)
            with mock.patch.object(probe, "find_update", return_value=update), \
                    mock.patch.object(probe, "game_view", return_value=view), \
                    mock.patch.object(probe, "run_game", side_effect=fake_run_game):
                result = probe.run_once(args, "big2-ps4_Shipping.elf", ["eboot.bin"], tmp / "loadexec.txt")
            self.assertEqual(seen["view"], view)
            self.assertTrue(result["stopped_by_launcher"])
            self.assertFalse(result["timed_out"])
            self.assertFalse(view.exists(), "the temporary view survived Stop")


if __name__ == "__main__":
    unittest.main(verbosity=2)
