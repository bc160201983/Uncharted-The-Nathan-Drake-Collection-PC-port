"""Regression tests for #434/#436/#322: PkgTool failures must show their readable cause.

Run: python tools/test_install_update_errors.py
"""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
_loader = importlib.machinery.SourceFileLoader("install_update_error_tests", str(ROOT / "tools" / "install_update.py"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
installer = importlib.util.module_from_spec(_spec)
_loader.exec_module(installer)

# Captured from the bundled tools/pkgtool/PkgTool.exe on a file that is not a PS4 package.
REAL_PKGTOOL_STDERR = (
    "Unhandled Exception: System.Exception: Invalid CNT header\r\n"
    "   at LibOrbisPkg.PKG.PkgReader.ReadHeader()\r\n"
    "   at LibOrbisPkg.PKG.PkgReader.ReadPkg()\r\n"
    "   at PkgTool.Program.<>c.<.cctor>b__6_8(String[] args)\r\n"
    "   at PkgTool.Verb.Run(Verb[] verbs, String[] args, String name)\r\n"
    "   at PkgTool.Program.Main(String[] args)\r\n"
)


class ToolProblemTests(unittest.TestCase):
    def test_real_exception_names_the_cause_not_the_last_stack_frame(self):
        self.assertEqual(installer.tool_problem(REAL_PKGTOOL_STDERR), "Invalid CNT header")

    def test_localized_exception_header_still_yields_the_cause(self):
        text = ("Exceção não tratada: System.Exception: Invalid CNT header\n"
                "   em LibOrbisPkg.PKG.PkgReader.ReadHeader()\n"
                "   em PkgTool.Program.Main(String[] args)\n")
        self.assertEqual(installer.tool_problem(text), "Invalid CNT header")

    def test_exception_without_message_keeps_the_type(self):
        text = "Unhandled Exception: System.IO.EndOfStreamException\r\n   at PkgTool.Program.Main(String[] args)\r\n"
        self.assertEqual(installer.tool_problem(text), "System.IO.EndOfStreamException")

    def test_no_output_is_empty(self):
        self.assertEqual(installer.tool_problem(""), "")
        self.assertEqual(installer.tool_problem("\r\n  \n"), "")

    def test_oem_bytes_are_decoded_not_mangled(self):
        raw = "Exceção não tratada: System.Exception: Invalid CNT header".encode("cp850")
        text = installer.decode_tool_output(raw)
        self.assertNotIn("\ufffd", text)
        if os.name == "nt":
            self.assertEqual(installer.tool_problem(text), "Invalid CNT header")

    def test_utf8_output_is_preferred(self):
        raw = "Offset Size Flags Index Enc Name\n".encode("utf-8")
        self.assertEqual(installer.decode_tool_output(raw), "Offset Size Flags Index Enc Name\n")


class RunToolTests(unittest.TestCase):
    def completed(self, returncode, stdout=b"", stderr=b""):
        return subprocess.CompletedProcess(args=[], returncode=returncode, stdout=stdout, stderr=stderr)

    def test_failure_raises_actionable_error_with_exception_message(self):
        output = self.completed(-532462766, stderr=REAL_PKGTOOL_STDERR.encode("ascii"))
        with mock.patch.object(installer.subprocess, "run", return_value=output):
            with self.assertRaises(installer.UpdateError) as caught:
                installer.entries("official-update.pkg")
        message = str(caught.exception)
        self.assertTrue(message.startswith("PkgTool could not read this file: Invalid CNT header."))
        self.assertIn("decrypted (fake) PS4 packages", message)
        self.assertIn("official PlayStation Network/retail PKG is encrypted", message)
        self.assertIn("Choose update folder", message)
        self.assertNotIn("Program.Main", message)
        self.assertNotIn("<.cctor>", message)

    def test_failure_without_stderr_uses_stdout_headline(self):
        output = self.completed(1, stdout=REAL_PKGTOOL_STDERR.encode("ascii"))
        with mock.patch.object(installer.subprocess, "run", return_value=output):
            with self.assertRaises(installer.UpdateError) as caught:
                installer.run_tool("pkg_listentries", "x.pkg")
        self.assertIn("Invalid CNT header", str(caught.exception))

    def test_failure_without_output_still_gives_guidance(self):
        with mock.patch.object(installer.subprocess, "run", return_value=self.completed(1)):
            with self.assertRaises(installer.UpdateError) as caught:
                installer.run_tool("pkg_listentries", "x.pkg")
        message = str(caught.exception)
        self.assertTrue(message.startswith("PkgTool could not read this file.\n\n"))
        self.assertIn("decrypted (fake) PS4 packages", message)

    def test_success_returns_decoded_stdout(self):
        listing = b"Offset Size Flags Index Enc Name\r\n0x0 0x10 0 0 PARAM_SFO\r\n"
        output = self.completed(0, stdout=listing)
        with mock.patch.object(installer.subprocess, "run", return_value=output) as run:
            text = installer.run_tool("pkg_listentries", "fake.pkg")
        self.assertEqual(text, listing.decode("utf-8"))
        self.assertEqual(run.call_args[0][0][0], str(installer.TOOL))

    @unittest.skipUnless(os.name == "nt" and installer.TOOL.is_file(), "needs the bundled PkgTool on Windows")
    def test_bundled_pkgtool_on_unreadable_file_shows_cause(self):
        with tempfile.TemporaryDirectory() as tmp:
            bogus = Path(tmp) / "not-a-pkg.pkg"
            bogus.write_bytes(bytes(range(64)))
            with self.assertRaises(installer.UpdateError) as caught:
                installer.run_tool("pkg_listentries", bogus)
        message = str(caught.exception)
        self.assertIn("Invalid CNT header", message)
        self.assertNotIn("Program.Main", message)
        self.assertIn("Choose update folder", message)


class FolderDiagnosticTests(unittest.TestCase):
    def test_missing_markers_name_both_checked_folders(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "extracted"
            folder.mkdir()
            with self.assertRaises(installer.UpdateError) as caught:
                installer.check_folder(folder, Path(tmp) / "game")
        message = str(caught.exception)
        self.assertIn("not an extracted game update", message)
        self.assertIn(f"- {folder / 'uroot'}: missing eboot.bin and sce_sys", message)
        self.assertIn(f"- {folder}: missing eboot.bin and sce_sys", message)
        self.assertIn("containing eboot.bin and sce_sys", message)

    def test_missing_sce_sys_is_named_when_eboot_exists(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "extracted"
            folder.mkdir()
            (folder / "eboot.bin").write_bytes(b"")
            with self.assertRaises(installer.UpdateError) as caught:
                installer.check_folder(folder, Path(tmp) / "game")
        message = str(caught.exception)
        self.assertIn(f"- {folder}: missing sce_sys", message)
        self.assertNotIn(f"- {folder}: missing eboot.bin", message)
        self.assertIn(f"- {folder / 'uroot'}: missing eboot.bin and sce_sys", message)

    def test_missing_eboot_is_named_when_sce_sys_exists(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "extracted"
            (folder / "sce_sys").mkdir(parents=True)
            with self.assertRaises(installer.UpdateError) as caught:
                installer.check_folder(folder, Path(tmp) / "game")
        message = str(caught.exception)
        self.assertIn(f"- {folder}: missing eboot.bin", message)
        self.assertNotIn(f"- {folder}: missing eboot.bin and sce_sys", message)


if __name__ == "__main__":
    unittest.main(verbosity=2)
