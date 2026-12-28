"""Tests for the launcher's stale-Windows-certificate-store fallback (#474) and prepare capture.

Run: python tools/test_tls_store.py
"""
import contextlib
import io
import ssl
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
sys.path.insert(0, str(ROOT / "tools"))
import tls_store  # noqa: E402
import updater  # noqa: E402
import vendor_dlls as dlls  # noqa: E402
import probe_uncharted as probe  # noqa: E402


class TlsStoreTests(unittest.TestCase):
    def test_expired_certificate_error_is_recognised_through_urlerror(self):
        cert_error = ssl.SSLCertVerificationError(
            "certificate verify failed: certificate has expired (_ssl.c:1087)")
        self.assertTrue(tls_store.is_certificate_expired(urllib.error.URLError(cert_error)))
        self.assertFalse(tls_store.is_certificate_expired(
            urllib.error.URLError("connection refused")))

    def test_expired_certificate_retries_once_with_root_store_context(self):
        cert_error = urllib.error.URLError(ssl.SSLCertVerificationError(
            "certificate has expired"))
        response = mock.MagicMock()
        context = object()
        with mock.patch.object(tls_store.urllib.request, "urlopen",
                               side_effect=[cert_error, response]) as urlopen, \
                mock.patch.object(tls_store, "root_store_context", return_value=context):
            result = tls_store.urlopen("https://api.github.com", timeout=5)
        self.assertIs(result, response)
        self.assertEqual(urlopen.call_count, 2)
        self.assertNotIn("context", urlopen.call_args_list[0].kwargs)
        self.assertIs(urlopen.call_args_list[1].kwargs["context"], context)

    def test_other_ssl_errors_are_not_retried_or_swallowed(self):
        error = urllib.error.URLError(ssl.SSLCertVerificationError("self-signed certificate"))
        with mock.patch.object(tls_store.urllib.request, "urlopen", side_effect=error) as urlopen:
            with self.assertRaises(urllib.error.URLError):
                tls_store.urlopen("https://api.github.com")
        self.assertEqual(urlopen.call_count, 1)

    def test_persistent_expiry_gives_actionable_message(self):
        cert_error = urllib.error.URLError(ssl.SSLCertVerificationError(
            "certificate has expired"))
        context = object()
        with mock.patch.object(tls_store.urllib.request, "urlopen", side_effect=cert_error), \
                mock.patch.object(tls_store, "root_store_context", return_value=context):
            with self.assertRaises(tls_store.TlsError) as caught:
                tls_store.urlopen("https://api.github.com")
        message = str(caught.exception)
        self.assertIn("certificate has expired", message)
        self.assertIn("Windows", message)
        self.assertIn("date and time", message)
        self.assertIsInstance(caught.exception, OSError)
        self.assertIsInstance(caught.exception, urllib.error.URLError)

    def test_tls_error_is_converted_to_caller_errors(self):
        error = tls_store.TlsError("certificate has expired")
        with mock.patch.object(tls_store, "urlopen", side_effect=error):
            with self.assertRaises(updater.UpdateError) as caught:
                updater.fetch_json("https://api.github.com/repos/x/releases")
            self.assertIn("certificate has expired", str(caught.exception))
            with self.assertRaises(dlls.DllError) as caught:
                dlls.fetch_json("https://api.github.com/repos/x/releases")
            self.assertIn("certificate has expired", str(caught.exception))

    def test_downloads_do_not_retry_persistent_certificate_expiry(self):
        error = tls_store.TlsError("certificate has expired")
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(tls_store, "urlopen", side_effect=error), \
                mock.patch.object(updater.time, "sleep") as sleep:
            release = {"url": "https://github.com/x/Uncharted-windows.zip", "size": 10,
                       "sha256": "0" * 64}
            with self.assertRaises(updater.UpdateError) as caught:
                updater.download(release, Path(tmp))
            self.assertIn("certificate has expired", str(caught.exception))
            self.assertFalse(sleep.called)
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(tls_store, "urlopen", side_effect=error), \
                mock.patch.object(dlls.time, "sleep") as sleep:
            with self.assertRaises(dlls.DllError) as caught:
                dlls.download_url("https://github.com/x/file.zip", Path(tmp) / "file.zip",
                                  expected_size=10)
            self.assertIn("certificate has expired", str(caught.exception))
            self.assertFalse(sleep.called)


class FakeProcess:
    def __init__(self, lines, returncode=0):
        self.stdout = io.StringIO("".join(lines))
        self.returncode = returncode
        self.wait_called = False

    def wait(self):
        self.wait_called = True
        return self.returncode


class PrepareCaptureTests(unittest.TestCase):
    def test_preparation_combines_stdout_and_stderr_in_failure(self):
        process = FakeProcess(["preparing\n", "warning on stderr\n",
                               "prepare failed: missing sce_module/libc.prx\n"], returncode=1)
        with mock.patch.object(probe.subprocess, "Popen", return_value=process) as popen, \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(probe.PrepareError) as caught:
                probe.prepare_scripts(Path("game"), "eboot.bin", Path("out"))
        kwargs = popen.call_args.kwargs
        self.assertEqual(kwargs["stdout"], probe.subprocess.PIPE)
        self.assertEqual(kwargs["stderr"], probe.subprocess.STDOUT)
        message = str(caught.exception)
        self.assertIn("warning on stderr", message)
        self.assertIn("missing sce_module/libc.prx", message)
        self.assertTrue(process.wait_called)

    def test_preparation_streams_combined_output_when_not_capturing(self):
        created = []

        def start(*args, **kwargs):
            process = FakeProcess(["line one\n", "line two\n"])
            created.append(process)
            return process

        out = io.StringIO()
        with mock.patch.object(probe.subprocess, "Popen", side_effect=start), \
                contextlib.redirect_stdout(out):
            probe.prepare_scripts(Path("game"), "eboot.bin", Path("out"))
        self.assertEqual(len(created), 3)
        self.assertEqual(out.getvalue().count("line one"), 3)
        self.assertTrue(all(process.wait_called for process in created))

    def test_preparation_quiet_when_capturing_for_launcher(self):
        created = []

        def start(*args, **kwargs):
            process = FakeProcess(["quiet\n"])
            created.append(process)
            return process

        out = io.StringIO()
        with mock.patch.object(probe.subprocess, "Popen", side_effect=start), \
                contextlib.redirect_stdout(out):
            probe.prepare_scripts(Path("game"), "eboot.bin", Path("out"), capture=True)
        self.assertEqual(out.getvalue(), "")
        self.assertEqual(len(created), 3)

    def test_prepare_failure_is_written_to_boot_log(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            game = base / "game"
            (game / "u1data" / "build" / "main").mkdir(parents=True)
            (game / "u1data" / "data.psarc").write_bytes(b"")
            (game / "u1data" / "build" / "main" / "bin.psarc").write_bytes(b"")
            args = mock.Mock(analysis_root=base / "analysis", user_dir=base / "user",
                             boot=True, cpu_only=False)
            err = io.StringIO()
            with mock.patch.object(probe, "prepare_scripts",
                                   side_effect=probe.PrepareError("bad dump")), \
                    contextlib.redirect_stderr(err):
                with self.assertRaises(SystemExit) as caught:
                    probe.run_game(args, game, "eboot.bin", ["eboot.bin"], base / "loadexec")
            self.assertEqual(caught.exception.code, 2)
            log = base / "analysis" / "uncharted" / "boot.log"
            self.assertTrue(log.is_file())
            text = log.read_text(encoding="utf-8")
            self.assertIn("bad dump", text)
            self.assertIn("ERROR: could not prepare eboot.bin", text)


if __name__ == "__main__":
    unittest.main()
