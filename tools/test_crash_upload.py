"""Tests for tools/crash_upload.py (permanent encrypted PrivateBin upload wrapper).

Run: python -m unittest tools.test_crash_upload (or discover -s tools).
Uses injected fake create/client; the live test only runs when GOW3_TEST_LIVE_PASTE=1.
"""
import os
from pathlib import Path
import sys
import time
import types
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import crash_upload  # noqa: E402


class FakeUrl:
    def __init__(self, value):
        self.value = value

    def unmask(self):
        return self.value


class FakeReceipt:
    def __init__(self, url, delete_token="delete-token-secret"):
        self.url = FakeUrl(url)
        self.delete_token = delete_token

    def __repr__(self):
        return "FakeReceipt(url=..., delete_token='********')"


class CrashUploadTests(unittest.TestCase):
    def test_default_servers_in_order_and_never_expiration(self):
        calls = []

        def create(text, **kwargs):
            calls.append((text, kwargs))
            if kwargs["server"] == crash_upload.DEFAULT_SERVERS[0]:
                raise RuntimeError("server down")
            return FakeReceipt("https://second.example/?id#key")

        env = dict(os.environ)
        env.pop(crash_upload.ENV_VAR, None)
        with mock.patch.dict(os.environ, env, clear=True):
            result = crash_upload.upload_text("SECRET REPORT", create_func=create, timeout=5.0)
        self.assertEqual(result, {"url": "https://second.example/?id#key",
                                  "server": crash_upload.DEFAULT_SERVERS[1]})
        self.assertEqual([call[1]["server"] for call in calls],
                         list(crash_upload.DEFAULT_SERVERS[:2]))
        for text, kwargs in calls:
            self.assertEqual(text, "SECRET REPORT")
            self.assertEqual(kwargs["expiration"], "never")
            self.assertEqual(kwargs["formatter"], "plaintext")
            self.assertEqual(kwargs["timeout"], 5.0)
        self.assertNotIn("delete_token", result)

    def test_environment_override_order_and_normalization(self):
        with mock.patch.dict(os.environ, {crash_upload.ENV_VAR:
                                          " https://a.example , https://b.example/ , "}):
            self.assertEqual(crash_upload.configured_servers(),
                             ("https://a.example/", "https://b.example/"))
            seen = []

            def create(text, **kwargs):
                seen.append(kwargs["server"])
                if kwargs["server"] == "https://a.example/":
                    raise RuntimeError("nope")
                return {"url": "https://b.example/?id#key"}

            result = crash_upload.upload_text("text", create_func=create)
        self.assertEqual(seen, ["https://a.example/", "https://b.example/"])
        self.assertEqual(result["server"], "https://b.example/")

    def test_empty_environment_override_falls_back_to_defaults(self):
        with mock.patch.dict(os.environ, {crash_upload.ENV_VAR: "   "}):
            self.assertEqual(crash_upload.configured_servers(),
                             crash_upload.DEFAULT_SERVERS)

    def test_all_servers_failing_raises_readable_error_without_report_text(self):
        secret = "UNIQUE-SECRET-REPORT-CONTENT-123"

        def create(text, **kwargs):
            raise RuntimeError(f"could not send {secret}")

        with self.assertRaises(crash_upload.UploadError) as caught:
            crash_upload.upload_text(secret, servers=["https://one.example/",
                                                      "https://two.example/"],
                                     create_func=create)
        message = str(caught.exception)
        self.assertIn("Could not upload the crash report", message)
        self.assertIn("https://one.example/", message)
        self.assertIn("https://two.example/", message)
        self.assertIn("RuntimeError", message)
        self.assertNotIn(secret, message)
        self.assertNotIn("delete-token", message)

    def test_missing_library_is_reported_without_network(self):
        secret = "UNIQUE-SECRET-REPORT-CONTENT-123"
        with mock.patch.dict(sys.modules, {"privatebin": None}):
            self.assertFalse(crash_upload.library_available())
            with self.assertRaises(crash_upload.UploadError) as caught:
                crash_upload.upload_text(secret, servers=["https://one.example/"])
        message = str(caught.exception)
        self.assertIn("privatebin", message.lower())
        self.assertIn("not installed", message.lower())
        self.assertNotIn(secret, message)

    def test_real_path_uses_privatebin_never_and_bounded_client_timeout(self):
        privatebin = types.ModuleType("privatebin")

        class Expiration:
            NEVER = object()

        class Formatter:
            PLAIN_TEXT = object()

        privatebin.Expiration = Expiration
        privatebin.Formatter = Formatter
        closed = []
        instances = []

        class FakeClient:
            def __init__(self, timeout):
                self.timeout = timeout

            def close(self):
                closed.append(self.timeout)

        class FakeHttpClient:
            def __init__(self, timeout=None):
                self.timeout = timeout
                self.closed = False

            def close(self):
                self.closed = True
                closed.append(self.timeout)

        class FakePrivateBin:
            def __init__(self, server, *, client):
                self.server = server
                self.client = client
                self.created = None
                instances.append(self)

            def create(self, text, **kwargs):
                self.created = (text, kwargs)
                return FakeReceipt("https://s.example/?id#key")

        privatebin.PrivateBin = FakePrivateBin
        httpx = types.ModuleType("httpx")
        httpx.Client = FakeHttpClient
        with mock.patch.dict(sys.modules, {"privatebin": privatebin, "httpx": httpx}):
            self.assertTrue(crash_upload.library_available())
            result = crash_upload.upload_text("REPORT TEXT", servers=["https://s.example/"],
                                              timeout=7.5)
        self.assertEqual(result, {"url": "https://s.example/?id#key",
                                  "server": "https://s.example/"})
        instance = instances[0]
        self.assertEqual(instance.server, "https://s.example/")
        self.assertEqual(instance.client.timeout, 7.5)
        self.assertEqual(instance.created[0], "REPORT TEXT")
        self.assertIs(instance.created[1]["expiration"], Expiration.NEVER)
        self.assertIs(instance.created[1]["formatter"], Formatter.PLAIN_TEXT)
        self.assertEqual(closed, [7.5])

    def test_client_factory_is_used_instead_of_httpx(self):
        privatebin = types.ModuleType("privatebin")
        privatebin.Expiration = types.SimpleNamespace(NEVER=object())
        privatebin.Formatter = types.SimpleNamespace(PLAIN_TEXT=object())

        class FakePrivateBin:
            def __init__(self, server, *, client):
                self.client = client

            def create(self, text, **kwargs):
                return FakeReceipt("https://s.example/?id#key")

        privatebin.PrivateBin = FakePrivateBin
        httpx = types.ModuleType("httpx")

        def unexpected_client(**kwargs):
            raise AssertionError("httpx.Client must not be used with client_factory")

        httpx.Client = unexpected_client
        factory_calls = []

        class FactoryClient:
            def close(self):
                factory_calls.append(("closed", self))

        client = FactoryClient()

        def factory(timeout):
            factory_calls.append(("timeout", timeout))
            return client

        with mock.patch.dict(sys.modules, {"privatebin": privatebin, "httpx": httpx}):
            result = crash_upload.upload_text("text", servers=["https://s.example/"],
                                              timeout=4.0, client_factory=factory)
        self.assertEqual(result["server"], "https://s.example/")
        self.assertEqual(factory_calls, [("timeout", 4.0), ("closed", client)])


    def test_total_timeout_bounds_a_slow_upload(self):
        def slow(text, **kwargs):
            time.sleep(1.0)
            return FakeReceipt("https://slow.example/?id#key")

        started = time.monotonic()
        with self.assertRaises(crash_upload.UploadError) as caught:
            crash_upload.upload_text("SECRET REPORT", create_func=slow, total_timeout=0.05)
        self.assertLess(time.monotonic() - started, 0.8)
        self.assertIn("timed out", str(caught.exception))
        self.assertNotIn("SECRET REPORT", str(caught.exception))

    def test_upload_disabled_by_env_is_rejected(self):
        with mock.patch.dict(os.environ, {"GOW3_CRASH_UPLOAD": "0"}):
            self.assertFalse(crash_upload.upload_enabled())
            with self.assertRaises(crash_upload.UploadError) as caught:
                crash_upload.upload_text("SECRET REPORT",
                                         create_func=lambda *a, **k: FakeReceipt("u"))
        self.assertIn("disabled", str(caught.exception).lower())
        self.assertNotIn("SECRET REPORT", str(caught.exception))


@unittest.skipUnless(os.environ.get("GOW3_TEST_LIVE_PASTE") == "1",
                     "set GOW3_TEST_LIVE_PASTE=1 for a live PrivateBin create/get/delete test")
class LiveCrashUploadTests(unittest.TestCase):
    def test_live_create_get_and_delete(self):
        import privatebin

        text = f"GOW3 crash_upload live test {time.time()} UNIQUE-LIVE-CONTENT"
        receipts = []

        def create(text, **kwargs):
            receipt = crash_upload._default_create(text, **kwargs)
            receipts.append(receipt)
            return receipt

        result = crash_upload.upload_text(text, create_func=create)
        try:
            paste = privatebin.get(result["url"])
            self.assertEqual(paste.text, text)
        finally:
            if receipts:
                privatebin.delete(result["url"], delete_token=receipts[0].delete_token)


if __name__ == "__main__":
    unittest.main()
