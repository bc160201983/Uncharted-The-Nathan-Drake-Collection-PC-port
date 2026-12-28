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
from unittest import mock
from urllib.parse import parse_qs, urlparse

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "launcher"))
import crash_report  # noqa: E402
import crash_upload  # noqa: E402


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

        def current_game(self):
            return {"name": "Uncharted", "exe": "eboot.bin"}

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
        self.assertIn("Create a GitHub crash report to include it, boot.log", reason)
        self.assertIn("The binary crash dump stays in the local crash folder", reason)
        self.assertNotIn("Please attach", reason)
        self.assertNotIn("drag the files", reason.lower())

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
        self.assertIn("Create a GitHub crash report to include boot.log", reason)
        self.assertNotIn("Please attach", reason)
        self.assertIsNone(self.reason_for("Nothing to report\n"))


class AutomatedCrashReportTests(unittest.TestCase):
    def make_files(self, folder, dump=True):
        boot = folder / "boot.log"
        boot.write_text("first line\nFault: read access to 0000000000000020\nhost #0 gow3-probe.exe+0x1234\n",
                        encoding="utf-8")
        report = folder / "crash-20261222-010000-42.txt"
        report.write_text("Fault: read access to 0000000000000020\nCrash report test body\n", encoding="utf-8")
        dump_path = folder / "crash-20261222-010000-42.dmp"
        if dump:
            dump_path.write_bytes(b"MDMP")
        return boot, report, dump_path

    def test_build_report_embeds_full_logs_in_collapsible_sections(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, dump_path = self.make_files(folder)
            report = crash_report.build_report(
                "The game crashed. A crash report was saved:\n" + str(report_path) +
                "\n\nFault: read access to 0000000000000020",
                boot_log=boot, report_path=report_path, dump_path=dump_path,
                hardware={"OS": "Windows 11", "CPU": "Test CPU 8-core", "GPU": "Test GPU 16 GB",
                          "RAM": "32.0 GiB"},
                version="0.9.0", game="Uncharted 2: Among Thieves", game_version="01.02",
                settings="hdr=0\nupscaler=dlss")
            self.assertIn("[Crash]", report["title"])
            self.assertIn("Uncharted 2", report["title"])
            self.assertIn("0.9.0", report["title"])
            self.assertIn("Test CPU 8-core", report["body"])
            self.assertIn("Test GPU 16 GB", report["body"])
            self.assertIn("32.0 GiB", report["body"])
            self.assertIn("Fault: read access", report["body"])
            self.assertIn("Crash report test body", report["body"])
            self.assertIn("host #0 gow3-probe.exe+0x1234", report["body"])
            self.assertIn("hdr=0", report["body"])
            self.assertIn(crash_report.ISSUE_TEMPLATE_URL, report["body"])
            self.assertNotIn("Files to attach", report["body"])
            self.assertNotIn("Drag these files", report["body"])
            self.assertIn("<details>", report["body"])
            self.assertIn(f"<summary>{report_path.name} — full text</summary>", report["body"])
            self.assertIn("<summary>boot.log — full text</summary>", report["body"])
            self.assertIn("first line\nFault: read access to 0000000000000020", report["body"])
            self.assertIn("The binary crash dump", report["body"])
            for name in ("boot.log", report_path.name, dump_path.name):
                self.assertIn(name, report["body"])
            self.assertEqual(report["files"], [str(boot), str(report_path), str(dump_path)])
            # These tiny logs fit in GitHub's prefilled-link limit, so the browser form itself
            # receives the complete collapsible report (not just the clipboard copy).
            self.assertTrue(report["inline_prefilled"])
            self.assertEqual(report["url_body"], report["body"])

    def test_missing_dump_is_not_listed_as_attached(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, dump_path = self.make_files(folder, dump=False)
            report = crash_report.build_report(
                "The game crashed.", boot_log=boot, report_path=report_path, dump_path=dump_path,
                hardware={"OS": "Windows", "CPU": "CPU", "GPU": "GPU", "RAM": "RAM"},
                version="0.9.0", game="Uncharted 1")
            self.assertEqual(report["files"], [str(boot), str(report_path)])
            self.assertNotIn(dump_path.name, report["body"])
            self.assertIn("<summary>boot.log — full text</summary>", report["body"])
            self.assertNotIn("The binary crash dump", report["body"])

    def test_issue_url_prefills_title_and_body(self):
        url = crash_report.issue_url("[Crash] Uncharted 1 (port 0.9.0)", "## Hardware\nTest GPU\n")
        parsed = urlparse(url)
        self.assertEqual(f"{parsed.scheme}://{parsed.netloc}{parsed.path}", crash_report.NEW_ISSUE_URL)
        query = parse_qs(parsed.query)
        self.assertEqual(query["title"], ["[Crash] Uncharted 1 (port 0.9.0)"])
        self.assertEqual(query["body"], ["## Hardware\nTest GPU\n"])
        self.assertLessEqual(len(url), crash_report.MAX_URL_LENGTH)

    def test_long_issue_body_is_shortened_but_keeps_the_beginning(self):
        body = "## Hardware\nTest GPU\n" + ("boot log line\n" * 3000)
        url = crash_report.issue_url("[Crash] Long report", body)
        self.assertLessEqual(len(url), crash_report.MAX_URL_LENGTH)
        query = parse_qs(urlparse(url).query)
        shortened = query["body"][0]
        self.assertTrue(shortened.startswith("## Hardware\nTest GPU\n"))
        self.assertIn("shortened to fit this GitHub link", shortened)
        self.assertNotIn("clipboard", shortened)

    def test_compact_url_body_fits_and_keeps_newest_log_lines_and_fences(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot = folder / "boot.log"
            boot.write_text("oldest line\n" + "\n".join(f"line {i}" for i in range(500)) +
                            "\nNEWEST-LOG-LINE\n``` injected heading\n", encoding="utf-8")
            report_path = folder / "crash-1.txt"
            report_path.write_text("Fault: test\n" + "report line\n" * 500 + "END-OF-REPORT\n", encoding="utf-8")
            report = crash_report.build_report(
                "The game crashed.\n```not a fence", boot_log=boot, report_path=report_path,
                hardware={"OS": "Windows", "CPU": "CPU", "GPU": "GPU", "RAM": "RAM"},
                version="0.9.0", game="Uncharted 3", settings="hdr=1\n" + "setting=value\n" * 500)
            url = crash_report.issue_url(report["title"], report["url_body"])
            self.assertLessEqual(len(url), crash_report.MAX_URL_LENGTH)
            body = parse_qs(urlparse(url).query)["body"][0]
            self.assertIn("Crash details", body)
            self.assertIn("NEWEST-LOG-LINE", body)
            self.assertIn("injected heading", body)
            # Log lines containing ``` must stay inside a longer code fence, not become Markdown.
            self.assertIn("````text", body)
            self.assertEqual(body.count("````text"), body.count("\n````\n"))
            # The full clipboard/bundle body keeps both the end of the report and the full settings.
            self.assertIn("END-OF-REPORT", report["body"])
            self.assertIn("setting=value", report["body"])
            self.assertIn("````text", report["body"])
            self.assertIn("oldest line", report["body"])
            self.assertNotIn("oldest line", body)
            self.assertFalse(report["inline_prefilled"])
            self.assertNotEqual(report["url_body"], report["body"])
            self.assertIn("shortened excerpts", report["url_body"])
            self.assertIn(f"<summary>crash-1.txt — latest lines</summary>", report["url_body"])
            self.assertIn("<summary>boot.log — latest lines</summary>", report["url_body"])

    def test_issue_url_shortening_closes_an_open_code_fence(self):
        body = "## Crash details\n```text\n" + ("log line\n" * 3000)
        url = crash_report.issue_url("[Crash] Fence", body, max_length=1200)
        self.assertLessEqual(len(url), 1200)
        shortened = parse_qs(urlparse(url).query)["body"][0]
        self.assertIn("shortened to fit this GitHub link", shortened)
        before_note = shortened.split("\n\n…", 1)[0]
        self.assertTrue(before_note.rstrip().endswith("```"))
        # The closing fence is a real line, so the note outside is not inside the code block.
        self.assertIn("\n```", before_note)

    def test_write_bundle_is_unique_and_keeps_full_text(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            report = {"title": "[Crash] Test", "body": "## Full report\n" + "x" * 20000,
                      "bundle_name": "crash-report-20261222-010203.md"}
            first = crash_report.write_bundle(report, folder)
            second = crash_report.write_bundle(report, folder)
            self.assertNotEqual(first, second)
            self.assertIn("[Crash] Test", first.read_text(encoding="utf-8"))
            self.assertIn("x" * 20000, first.read_text(encoding="utf-8"))
            for number in range(3, 102):
                (folder / f"crash-report-20261222-010203-{number}.md").write_text("old", encoding="utf-8")
            third = crash_report.write_bundle(report, folder)
            self.assertEqual(third.name, "crash-report-20261222-010203-102.md")
            self.assertIn("[Crash] Test", third.read_text(encoding="utf-8"))

    def test_hardware_info_never_raises(self):
        info = crash_report.hardware_info()
        for key in ("OS", "CPU", "GPU", "RAM"):
            self.assertIn(key, info)
            self.assertTrue(info[key])

    def test_launcher_report_flow_prefills_browser_and_clipboard(self):
        class Root:
            def __init__(self):
                self.clipboard = ""

            def clipboard_clear(self):
                self.clipboard = ""

            def clipboard_append(self, text):
                self.clipboard += text

            def update_idletasks(self):
                pass

        class Fake:
            def __init__(self, log):
                self.root = Root()
                self.log = log
                self.opened_logs = False

            def latest_log(self):
                return self.log

            def current_game(self):
                return {"name": "Uncharted: Drake's Fortune", "key": "u1"}

            def game_dir(self):
                return self.log.parent

            def game_settings(self):
                return {"upscale": "quality"}

            def open_logs(self):
                self.opened_logs = True

            def copy_clipboard(self, text):
                return launcher.Launcher.copy_clipboard(self, text)

        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, dump_path = self.make_files(folder)
            reason = ("The game crashed. A crash report was saved:\n" + str(report_path) +
                      "\nCrash dump: " + str(dump_path) + "\n\nFault: read access\n  host #0 gow3-probe.exe+0x1")
            fake = Fake(boot)
            with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "0"}), \
            mock.patch.object(crash_upload, "upload_text", side_effect=AssertionError("disabled upload must not be called")), \
                    mock.patch.object(launcher.messagebox, "showinfo") as showinfo, \
                    mock.patch.object(launcher.webbrowser, "open", return_value=True) as browser, \
                    mock.patch.object(launcher.updater, "installed_version", return_value=(0, 9, 0)), \
                    mock.patch.object(launcher.os, "startfile", create=True):
                launcher.Launcher.report_crash(fake, reason)
            self.assertTrue(browser.called)
            url = browser.call_args.args[0]
            query = parse_qs(urlparse(url).query)
            self.assertIn("[Crash]", query["title"][0])
            self.assertIn("Uncharted", query["title"][0])
            self.assertIn("port 0.9.0", query["title"][0])
            self.assertNotIn("(0,", query["title"][0])
            self.assertIn("Crash details", query["body"][0])
            self.assertIn("boot.log", query["body"][0])
            self.assertIn("Crash report test body", fake.root.clipboard)
            self.assertIn("upscale", fake.root.clipboard)
            self.assertIn("<details>", fake.root.clipboard)
            self.assertIn("<summary>boot.log — full text</summary>", fake.root.clipboard)
            self.assertNotIn("Files to attach", query["body"][0])
            self.assertNotIn("Drag these files", query["body"][0])
            self.assertTrue(fake.root.clipboard == query["body"][0])
            self.assertTrue(showinfo.called)
            self.assertIn("complete report already filled in", showinfo.call_args.args[1])
            self.assertIn("collapsible Logs sections", showinfo.call_args.args[1])
            self.assertNotIn("drag", showinfo.call_args.args[1].lower())
            self.assertFalse(fake.opened_logs)
            self.assertTrue(list(folder.glob("crash-report-*.md")))

    def test_launcher_report_flow_falls_back_to_manual_when_browser_fails(self):
        class Root:
            clipboard = ""
            def clipboard_clear(self): self.clipboard = ""
            def clipboard_append(self, text): self.clipboard += text
            def update_idletasks(self): pass

        class Fake:
            def __init__(self, log):
                self.root = Root()
                self.log = log
            def latest_log(self): return self.log
            def current_game(self): return {"name": "Uncharted 2", "key": "u2"}
            def game_dir(self): return self.log.parent
            def game_settings(self): return {}
            def open_logs(self): pass
            def copy_clipboard(self, text):
                return launcher.Launcher.copy_clipboard(self, text)

        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            reason = "The game crashed. A crash report was saved:\n" + str(report_path) + "\n\nFault: test"
            fake = Fake(boot)
            with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "0"}), \
            mock.patch.object(crash_upload, "upload_text", side_effect=AssertionError("disabled upload must not be called")), \
                    mock.patch.object(launcher.messagebox, "showwarning") as warning, \
                    mock.patch.object(launcher.webbrowser, "open", return_value=False), \
                    mock.patch.object(launcher.os, "startfile", create=True):
                launcher.Launcher.report_crash(fake, reason)
            self.assertTrue(warning.called)
            text = warning.call_args.args[1]
            self.assertIn(crash_report.NEW_ISSUE_URL, text)
            self.assertIn("clipboard", text)
            self.assertIn("boot.log", text)
            self.assertIn("Crash details", fake.root.clipboard)

    def test_launcher_large_logs_keep_full_report_on_clipboard_for_one_paste(self):
        class Root:
            clipboard = ""

            def clipboard_clear(self):
                self.clipboard = ""

            def clipboard_append(self, text):
                self.clipboard += text

            def update_idletasks(self):
                pass

        class Fake:
            def __init__(self, log):
                self.root = Root()
                self.log = log
                self.shown = None

            def latest_log(self):
                return self.log

            def current_game(self):
                return {"name": "Uncharted: Drake's Fortune", "key": "u1"}

            def game_dir(self):
                return self.log.parent

            def game_settings(self):
                return {}

            def open_logs(self):
                pass

            def copy_clipboard(self, text):
                return launcher.Launcher.copy_clipboard(self, text)

            def show_text_report(self, title, text):
                self.shown = (title, text)

        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, dump_path = self.make_files(folder, dump=False)
            boot.write_text("OLDEST-UNIQUE-LINE\n" + "log line\n" * 5000 + "NEWEST-LINE\n",
                            encoding="utf-8")
            reason = ("The game crashed. A crash report was saved:\n" + str(report_path) +
                      "\n\nFault: test")
            fake = Fake(boot)
            with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "0"}), \
            mock.patch.object(crash_upload, "upload_text", side_effect=AssertionError("disabled upload must not be called")), \
                    mock.patch.object(launcher.messagebox, "showinfo") as showinfo, \
                    mock.patch.object(launcher.webbrowser, "open", return_value=True) as browser, \
                    mock.patch.object(launcher.updater, "installed_version", return_value=(0, 9, 2)):
                launcher.Launcher.report_crash(fake, reason)
            self.assertTrue(browser.called)
            url = browser.call_args.args[0]
            self.assertLessEqual(len(url), crash_report.MAX_URL_LENGTH)
            prefilled = parse_qs(urlparse(url).query)["body"][0]
            self.assertIn("shortened excerpts", prefilled)
            self.assertIn("<summary>boot.log — latest lines</summary>", prefilled)
            self.assertNotIn("OLDEST-UNIQUE-LINE", prefilled)
            self.assertNotIn("Files to attach", prefilled)
            self.assertIn("<summary>boot.log — full text</summary>", fake.root.clipboard)
            self.assertIn("OLDEST-UNIQUE-LINE", fake.root.clipboard)
            self.assertIn("NEWEST-LINE", fake.root.clipboard)
            message = showinfo.call_args.args[1]
            self.assertIn("shortened report", message)
            self.assertIn("Ctrl+V", message)
            self.assertIn("complete report is on your clipboard", message)
            self.assertNotIn("drag", message.lower())
            bundle = next(folder.glob("crash-report-*.md"))
            self.assertIn("OLDEST-UNIQUE-LINE", bundle.read_text(encoding="utf-8"))

    def test_uploaded_report_links_permanent_paste_and_keeps_url_compact(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            boot.write_text("OLDEST-UNIQUE-LINE\n" + "log line\n" * 5000 +
                            "NEWEST-UNIQUE-LINE\n", encoding="utf-8")
            report_path.write_text("REPORT-FULL-MARKER\n" + "report line\n" * 1500,
                                   encoding="utf-8")
            link = "https://privatebin.mupim.ar/?abc123#key"
            uploaded = {}

            def uploader(text):
                uploaded["text"] = text
                return {"url": link, "server": "https://privatebin.mupim.ar/", "delete_url": None}

            report = crash_report.build_report(
                "The game crashed.\nFault: read access", boot_log=boot,
                report_path=report_path, dump_path=_dump,
                hardware={"OS": "Windows 11", "CPU": "Test CPU 8-core",
                          "GPU": "Test GPU 16 GB", "RAM": "32.0 GiB"},
                version="0.9.3", game="Uncharted 2: Among Thieves", game_version="01.02",
                settings="hdr=1\nupscaler=dlss", upload_logs=True, uploader=uploader)
            # The uploaded paste has the same complete title + body content as the local bundle.
            self.assertTrue(uploaded["text"].startswith(f"# {report['title']}\n\n"))
            for expected in ("Fault: read access", "OLDEST-UNIQUE-LINE", "NEWEST-UNIQUE-LINE",
                             "REPORT-FULL-MARKER", "hdr=1", "Test GPU 16 GB",
                             crash_report.ISSUE_TEMPLATE_URL):
                self.assertIn(expected, uploaded["text"])
            self.assertEqual(uploaded["text"], f"# {report['title']}\n\n" +
                             crash_report._compose_body(
                                 "The game crashed.\nFault: read access",
                                 report["hardware"], report["files"], "0.9.3",
                                 "Uncharted 2: Among Thieves", "01.02", "", "hdr=1\nupscaler=dlss",
                                 "REPORT-FULL-MARKER\n" + "report line\n" * 1500,
                                 "OLDEST-UNIQUE-LINE\n" + "log line\n" * 5000 +
                                 "NEWEST-UNIQUE-LINE", dump_name="",
                                 report_name=report_path.name, log_name=boot.name))
            self.assertEqual(report["log_url"], link)
            self.assertEqual(report["upload_error"], "")
            phrase = ("Complete crash report and boot.log (client-side encrypted, stored "
                      f"permanently): {link}")
            self.assertIn(phrase, report["body"])
            self.assertIn(phrase, report["url_body"])
            self.assertIn("OLDEST-UNIQUE-LINE", report["body"])
            self.assertIn("REPORT-FULL-MARKER", report["body"])
            self.assertTrue(report["inline_prefilled"])
            self.assertNotIn("OLDEST-UNIQUE-LINE", report["url_body"])
            self.assertNotIn("REPORT-FULL-MARKER", report["url_body"])
            self.assertLess(len(report["url_body"]), len(report["body"]))
            url = crash_report.issue_url(report["title"], report["url_body"])
            self.assertLessEqual(len(url), crash_report.MAX_URL_LENGTH)
            prefilled = parse_qs(urlparse(url).query)["body"][0]
            self.assertIn(phrase, prefilled)
            self.assertIn("Crash details", prefilled)
            self.assertIn("Test GPU 16 GB", prefilled)
            self.assertNotIn("OLDEST-UNIQUE-LINE", prefilled)

    def test_upload_logs_uses_crash_upload_module_by_default(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            calls = []
            module = mock.Mock()
            link = "https://privatebin.mupim.ar/?xyz#key"

            def fake_upload(text):
                calls.append(text)
                return {"url": link, "server": "https://privatebin.mupim.ar/"}

            module.upload_text = fake_upload
            with mock.patch.dict(sys.modules, {"crash_upload": module}):
                report = crash_report.build_report(
                    "The game crashed.", boot_log=boot, report_path=report_path,
                    hardware={"OS": "Windows", "CPU": "CPU", "GPU": "GPU", "RAM": "RAM"},
                    version="0.9.3", game="Uncharted 1", upload_logs=True)
            self.assertEqual(len(calls), 1)
            self.assertIn("Crash report test body", calls[0])
            self.assertIn("first line", calls[0])
            self.assertEqual(report["log_url"], link)
            self.assertTrue(report["inline_prefilled"])
            self.assertIn(link, report["body"])
            self.assertIn(link, report["url_body"])

    def test_upload_failure_keeps_exact_offline_fallback(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            boot.write_text("OLDEST-UNIQUE-LINE\n" + "log line\n" * 5000 +
                            "NEWEST-UNIQUE-LINE\n", encoding="utf-8")
            report_path.write_text("REPORT-FULL-MARKER\n" + "report line\n" * 1500,
                                   encoding="utf-8")
            kwargs = dict(
                boot_log=boot, report_path=report_path, dump_path=_dump,
                hardware={"OS": "Windows 11", "CPU": "CPU", "GPU": "GPU", "RAM": "RAM"},
                version="0.9.3", game="Uncharted 3", settings="hdr=1")
            offline = crash_report.build_report("The game crashed.\nFault: test", **kwargs)

            def failing(text):
                raise RuntimeError("network unavailable while sending " + text)

            failed = crash_report.build_report("The game crashed.\nFault: test",
                                               upload_logs=True, uploader=failing, **kwargs)
            self.assertEqual(failed["log_url"], "")
            self.assertIn("network unavailable", failed["upload_error"])
            self.assertNotIn("REPORT-FULL-MARKER", failed["upload_error"])
            self.assertNotIn("OLDEST-UNIQUE-LINE", failed["upload_error"])
            self.assertEqual(failed["body"], offline["body"])
            self.assertEqual(failed["url_body"], offline["url_body"])
            self.assertEqual(failed["inline_prefilled"], offline["inline_prefilled"])
            self.assertNotIn("Complete crash report and boot.log", failed["body"])

    def test_offline_report_does_not_import_or_call_upload(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            module = mock.Mock()
            module.upload_text.side_effect = AssertionError("upload must not be called")
            with mock.patch.dict(sys.modules, {"crash_upload": module}):
                report = crash_report.build_report(
                    "The game crashed.", boot_log=boot, report_path=report_path,
                    hardware={"OS": "Windows", "CPU": "CPU", "GPU": "GPU", "RAM": "RAM"},
                    version="0.9.3", game="Uncharted 1")
            self.assertEqual(report["log_url"], "")
            self.assertEqual(report["upload_error"], "")
            module.upload_text.assert_not_called()

    def test_fallback_text_has_links_and_reason(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, dump_path = self.make_files(folder)
            text = launcher.fallback_crash_text("The game crashed.\nFault: test", boot, report_path, dump_path,
                                                "helper missing")
            for expected in ("Fault: test", crash_report.NEW_ISSUE_URL, crash_report.ISSUE_TEMPLATE_URL,
                             "boot.log", report_path.name, dump_path.name, "helper missing"):
                self.assertIn(expected, text)
            self.assertIn("<details>", text)
            self.assertIn("<summary>boot.log — full text</summary>", text)
            self.assertIn("<summary>crash-20261222-010000-42.txt — full text</summary>", text)
            self.assertIn("Crash report test body", text)
            self.assertIn("The binary crash dump", text)
            self.assertNotIn("Files to attach", text)
            self.assertNotIn("drag these", text.lower())

    def test_manual_fallback_copies_text_and_gives_links(self):
        class Root:
            clipboard = ""
            def clipboard_clear(self): self.clipboard = ""
            def clipboard_append(self, text): self.clipboard += text
            def update_idletasks(self): pass

        class Fake:
            def __init__(self, log):
                self.root = Root()
                self.log = log
                self.shown = None
            def latest_log(self): return self.log
            def copy_clipboard(self, text): return launcher.Launcher.copy_clipboard(self, text)
            def show_text_report(self, title, text): self.shown = (title, text)

        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            fake = Fake(boot)
            with mock.patch.object(launcher.messagebox, "showwarning") as warning, \
                    mock.patch.object(launcher.os, "startfile", create=True):
                launcher.Launcher.manual_crash_report(fake, "The game crashed.\nFault: test", "helper missing")
            self.assertTrue(warning.called)
            message = warning.call_args.args[1]
            self.assertIn(crash_report.NEW_ISSUE_URL, message)
            self.assertIn(crash_report.ISSUE_TEMPLATE_URL, message)
            self.assertIn("helper missing", message)
            self.assertIn("Fault: test", fake.root.clipboard)
            self.assertIn("<summary>boot.log — full text</summary>", fake.root.clipboard)
            self.assertNotIn("Files to attach", fake.root.clipboard)
            self.assertIn("Fault: test", fake.shown[1])

    def test_clipboard_and_bundle_failure_still_shows_report_text(self):
        class Root:
            def clipboard_clear(self): raise RuntimeError("clipboard busy")
            def clipboard_append(self, text): raise RuntimeError("clipboard busy")
            def update_idletasks(self): pass

        class Fake:
            def __init__(self, log):
                self.root = Root()
                self.log = log
                self.shown = []
            def latest_log(self): return self.log
            def current_game(self): return {"name": "Uncharted 1", "key": "u1"}
            def game_dir(self): return self.log.parent
            def game_settings(self): return {}
            def copy_clipboard(self, text): return launcher.Launcher.copy_clipboard(self, text)
            def show_text_report(self, title, text): self.shown.append((title, text))

        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            reason = "The game crashed. A crash report was saved:\n" + str(report_path) + "\n\nFault: test"
            fake = Fake(boot)
            with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "0"}), \
            mock.patch.object(crash_upload, "upload_text", side_effect=AssertionError("disabled upload must not be called")), \
                    mock.patch.object(launcher.messagebox, "showwarning") as warning, \
                    mock.patch.object(launcher.webbrowser, "open", return_value=False), \
                    mock.patch.object(launcher.os, "startfile", create=True), \
                    mock.patch.object(Path, "write_text", side_effect=OSError("read-only")):
                launcher.Launcher.report_crash(fake, reason)
            self.assertTrue(fake.shown)
            self.assertIn("Fault: test", fake.shown[0][1])
            text = warning.call_args.args[1]
            self.assertNotIn("saved crash-report file", text)
            self.assertNotIn("The complete report text is on your clipboard", text)
            self.assertIn("separate crash report window", text)

    def _launcher_fake(self, log):
        class Root:
            clipboard = ""
            def clipboard_clear(self): self.clipboard = ""
            def clipboard_append(self, text): self.clipboard += text
            def update_idletasks(self): pass

        class Fake:
            def __init__(self, log):
                self.root = Root()
                self.log = log
            def latest_log(self): return self.log
            def current_game(self): return {"name": "Uncharted 2", "key": "u2"}
            def game_dir(self): return self.log.parent
            def game_settings(self): return {}
            def open_logs(self): pass
            def copy_clipboard(self, text):
                return launcher.Launcher.copy_clipboard(self, text)

        return Fake(log)

    def test_launcher_report_flow_links_permanent_encrypted_upload(self):
        link = "https://privatebin.mupim.ar/?abc123#secretkey"
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            boot.write_text("LOG-MARKER\n" * 2000, encoding="utf-8")
            reason = "The game crashed. A crash report was saved:\n" + str(report_path) + "\n\nFault: test"
            fake = self._launcher_fake(boot)
            with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "1"}), \
                    mock.patch.object(crash_upload, "upload_text",
                                      return_value={"url": link, "server": "https://privatebin.mupim.ar/"}) as upload, \
                    mock.patch.object(launcher.messagebox, "showinfo") as showinfo, \
                    mock.patch.object(launcher.webbrowser, "open", return_value=True) as browser, \
                    mock.patch.object(launcher.os, "startfile", create=True):
                launcher.Launcher.report_crash(fake, reason)
            self.assertTrue(upload.called)
            self.assertIn("Crash details", upload.call_args.args[0])
            self.assertIn("LOG-MARKER", upload.call_args.args[0])
            url = browser.call_args.args[0]
            query = parse_qs(urlparse(url).query)
            self.assertLessEqual(len(url), crash_report.MAX_URL_LENGTH)
            self.assertIn(link, query["body"][0])
            self.assertIn("client-side encrypted", query["body"][0])
            self.assertIn(link, fake.root.clipboard)
            message = showinfo.call_args.args[1]
            self.assertIn("permanent, client-side encrypted", message)
            self.assertIn("Keep the encrypted paste link", message)
            bundle = next(folder.glob("crash-report-*.md"))
            self.assertIn(link, bundle.read_text(encoding="utf-8"))

    def test_launcher_report_flow_shows_upload_failure_note_and_falls_back(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            reason = "The game crashed. A crash report was saved:\n" + str(report_path) + "\n\nFault: test"
            fake = self._launcher_fake(boot)
            failure = crash_upload.UploadError("all PrivateBin servers failed")
            with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "1"}), \
                    mock.patch.object(crash_upload, "upload_text", side_effect=failure), \
                    mock.patch.object(launcher.messagebox, "showinfo") as showinfo, \
                    mock.patch.object(launcher.webbrowser, "open", return_value=True) as browser, \
                    mock.patch.object(launcher.updater, "installed_version", return_value=(0, 9, 3)), \
                    mock.patch.object(launcher.os, "startfile", create=True):
                launcher.Launcher.report_crash(fake, reason)
            message = showinfo.call_args.args[1]
            self.assertIn("Log upload failed", message)
            self.assertIn("all PrivateBin servers failed", message)
            self.assertIn("complete report already filled in", message)
            query = parse_qs(urlparse(browser.call_args.args[0]).query)
            self.assertIn("boot.log", query["body"][0])

    def test_upload_disabled_by_env_skips_upload_without_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, dump_path = self.make_files(folder)
            with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "0"}), \
                    mock.patch.object(crash_upload, "upload_text",
                                      side_effect=AssertionError("must not upload")):
                report = crash_report.build_report(
                    "The game crashed.\nFault: read access", boot_log=boot,
                    report_path=report_path, dump_path=dump_path,
                    hardware={"OS": "Windows 11", "CPU": "Test CPU", "GPU": "Test GPU",
                              "RAM": "16 GiB"},
                    version="0.9.3", game="Uncharted 2", upload_logs=True)
            self.assertEqual(report["log_url"], "")
            self.assertEqual(report["upload_error"], "")
            self.assertIn("Crash report test body", report["body"])

    def test_uploaded_url_body_keeps_link_even_for_very_long_url(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            boot, report_path, _dump = self.make_files(folder, dump=False)
            boot.write_text("LOG\n" * 5000, encoding="utf-8")
            report_path.write_text("REPORT\n" * 3000, encoding="utf-8")
            link = "https://privatebin.example/?" + "a" * 4800 + "#key"
            report = crash_report.build_report(
                "The game crashed.\nFault: read access", boot_log=boot,
                report_path=report_path,
                hardware={"OS": "Windows 11", "CPU": "Test CPU", "GPU": "Test GPU",
                          "RAM": "16 GiB"},
                version="0.9.3", game="Uncharted 2",
                uploader=lambda text: {"url": link})
            self.assertEqual(report["log_url"], link)
            self.assertIn(link, report["url_body"])
            self.assertTrue(report["inline_prefilled"])
            url = crash_report.issue_url(report["title"], report["url_body"])
            self.assertLessEqual(len(url), crash_report.MAX_URL_LENGTH)
            self.assertIn("privatebin.example", url)

    def test_crash_report_paths_from_launcher_reason(self):
        report, dump = launcher.crash_report_paths(
            "The game crashed. A crash report was saved:\nC:\\port\\crash-1.txt\n"
            "Crash dump: C:\\port\\crash-1.dmp\n\nFault: test")
        self.assertEqual(report, "C:\\port\\crash-1.txt")
        self.assertEqual(dump, "C:\\port\\crash-1.dmp")
        report, dump = launcher.crash_report_paths(
            "The game froze. A report of where it stopped was saved:\nC:\\port\\hang-1.txt\n\nPlease attach")
        self.assertEqual(report, "C:\\port\\hang-1.txt")
        self.assertIsNone(dump)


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
