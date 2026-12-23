"""Tests of launcher/vendor_dlls.py, using only temporary folders and a loopback HTTP server.

Run: python tools/test_vendor_dlls.py
"""
import hashlib
import http.server
import json
import os
import shutil
import sys
import tempfile
import threading
import unittest
import zipfile
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
import vendor_dlls as dlls  # noqa: E402


def dll_bytes(tag=b"payload"):
    return b"MZ" + tag + b"\x00" * 32


def sha256(data):
    return hashlib.sha256(data).hexdigest()


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


class LocalServer:
    """A loopback static file server for mocked GitHub API responses and downloads."""

    def __init__(self, folder):
        self.folder = Path(folder)
        handler = lambda *args, **kwargs: QuietHandler(*args, directory=str(self.folder), **kwargs)
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *exc):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)

    @property
    def base(self):
        return f"http://127.0.0.1:{self.port}"


class FakeResponse:
    """A minimal urlopen response for download/resume tests."""

    def __init__(self, status=200, headers=None, chunks=(), error=None):
        self.status = status
        self.headers = headers or {}
        self.chunks = list(chunks)
        self.error = error

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def read(self, size=-1):
        if self.chunks:
            return self.chunks.pop(0)
        if self.error is not None:
            error, self.error = self.error, None
            raise error
        return b""


class VersionTests(unittest.TestCase):
    def test_parse_and_text(self):
        self.assertEqual(dlls.parse_version("v310.9.16"), (310, 9, 16))
        self.assertEqual(dlls.parse_version("310,9,16,0"), (310, 9, 16, 0))
        self.assertEqual(dlls.parse_version(" 2.3.0 "), (2, 3, 0))
        for bad in ("", "dlss", "1.2.3.4.5", "v", None, "1..2"):
            self.assertIsNone(dlls.parse_version(bad), bad)
        self.assertEqual(dlls.version_text((310, 9, 16, 0)), "310.9.16")
        self.assertEqual(dlls.version_text((2, 3)), "2.3")

    def test_compare(self):
        self.assertLess(dlls.compare_versions((310, 9, 1), (310, 9, 16)), 0)
        self.assertGreater(dlls.compare_versions((2, 14, 16), (2, 9, 99)), 0)
        self.assertEqual(dlls.compare_versions((310, 9, 16, 0), (310, 9, 16)), 0)
        self.assertTrue(dlls.versions_equal((3, 0, 2, 0), (3, 0, 2)))
        self.assertLess(dlls.compare_versions((1, 2, 9), (1, 2, 10)), 0)


class ManifestTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.raw = json.loads((ROOT / "launcher" / "vendor_dlls.json").read_text(encoding="utf-8"))

    def copy(self):
        # Deep copy helper: json round-trip keeps the test fixtures independent.
        return json.loads(json.dumps(self.raw))

    def test_real_manifest(self):
        manifest = dlls.validate_manifest(self.raw)
        components = {item["id"]: item for item in manifest["components"]}
        self.assertEqual(components["nvidia_dlss"]["mode"], "loaded")
        self.assertEqual(components["nvidia_dlss"]["files"], ["nvngx_dlss.dll", "nvngx_dlssg.dll"])
        self.assertEqual(components["nvidia_streamline"]["mode"], "unused")
        self.assertNotIn("amd_fsr", components)  # FSR is bundled, not a launcher download
        self.assertEqual(components["intel_xess"]["mode"], "loaded")
        self.assertEqual(components["intel_xess"]["files"], ["libxess.dll"])
        self.assertEqual(components["intel_xess"]["roles"], {"xess": ["libxess.dll"]})
        nvidia = dlls.pinned_candidate(components["nvidia_dlss"])
        self.assertEqual(nvidia["version"], (310, 9, 16))
        self.assertEqual(nvidia["files"]["nvngx_dlss.dll"]["size"], 58956912)
        self.assertEqual(len(nvidia["files"]["nvngx_dlss.dll"]["sha256"]), 64)
        self.assertTrue(nvidia["verify_file_version"])
        for component in components.values():
            candidate = dlls.pinned_candidate(component)
            self.assertIsNotNone(candidate)
            self.assertEqual(candidate["version"], dlls.parse_version(component["release"]["version"]))

    def test_invalid_manifests_raise_clear_errors(self):
        env = {dlls.ALLOW_LOCAL_ENV: "0"}
        cases = []

        data = self.copy()
        data["schema"] = 2
        cases.append(("schema", data))
        data = self.copy()
        data["components"].append(dict(data["components"][0]))
        cases.append(("duplicate id", data))
        data = self.copy()
        data["components"][0]["files"][0] = "../nvngx_dlss.dll"
        cases.append(("unsafe file name", data))
        data = self.copy()
        data["components"][0]["source"]["type"] = "ftp"
        cases.append(("unknown source", data))
        data = self.copy()
        data["components"][0]["source"]["paths"].pop("nvngx_dlssg.dll")
        cases.append(("missing source path", data))
        data = self.copy()
        del data["components"][0]["release"]
        cases.append(("loaded without pinned release", data))
        data = self.copy()
        data["components"][0]["release"]["files"]["nvngx_dlss.dll"]["url"] = "http://example.com/nvngx_dlss.dll"
        cases.append(("non-HTTPS URL", data))
        with mock.patch.dict(os.environ, env, clear=False):
            for label, data in cases:
                with self.subTest(label=label), self.assertRaises(dlls.DllError):
                    dlls.validate_manifest(data)

    def test_manifest_file_roundtrip(self):
        manifest = dlls.load_manifest(ROOT / "launcher" / "vendor_dlls.json")
        self.assertEqual(len(manifest["components"]), 3)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "bad.json"
            path.write_text("{not json", encoding="utf-8")
            with self.assertRaises(dlls.DllError):
                dlls.load_manifest(path)


class StatusAndWarningTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.root = Path(self.folder.name)
        self.manager = dlls.DllManager(self.root)
        self.out = self.root / "gow3_pc" / "out"
        self.out.mkdir(parents=True)

    def tearDown(self):
        self.folder.cleanup()

    def write(self, name, data=b"MZ" + b"x" * 10):
        (self.out / name).write_bytes(data)

    def test_missing_roles_and_outdated_versions(self):
        results = self.manager.local_results()
        status = results["nvidia_dlss"]["status"]
        self.assertEqual(status["missing"], ["nvngx_dlss.dll", "nvngx_dlssg.dll"])
        self.assertTrue(status["needs_update"])
        warning = self.manager.warnings(results, "dlss", False)[0]
        self.assertEqual(warning["missing"], ["nvngx_dlss.dll"])
        self.assertEqual(warning["button_text"], "DOWNLOAD")
        self.assertTrue(warning["short"].startswith("NVIDIA DLSS DLLs are missing."))
        warning = self.manager.warnings(results, "dlss", True)[0]
        self.assertEqual(warning["missing"], ["nvngx_dlss.dll", "nvngx_dlssg.dll"])
        self.assertTrue(warning["short"].startswith(
            "NVIDIA DLSS and Frame Generation DLLs are missing."))
        self.assertEqual(self.manager.warnings(results, "fsr4", True), [])
        self.assertEqual(self.manager.warnings(results, "off", False), [])
        warning = self.manager.warnings(results, "xess", False)[0]
        self.assertEqual(warning["component_id"], "intel_xess")
        self.assertEqual(warning["missing"], ["libxess.dll"])
        self.assertTrue(warning["short"].startswith("Intel XeSS DLLs are missing."))

        self.write("nvngx_dlss.dll")
        self.write("nvngx_dlssg.dll")
        versions = {"nvngx_dlss.dll": (310, 9, 1, 0), "nvngx_dlssg.dll": (310, 9, 1, 0)}
        with mock.patch.object(dlls, "read_file_version", side_effect=lambda path: versions[Path(path).name]):
            results = self.manager.local_results()
            status = results["nvidia_dlss"]["status"]
            self.assertTrue(status["installed"])
            self.assertTrue(status["outdated"])
            self.assertEqual(status["outdated_files"], ["nvngx_dlss.dll", "nvngx_dlssg.dll"])
            warning = self.manager.warnings(results, "dlss", False)[0]
            self.assertEqual(warning["outdated"], ["nvngx_dlss.dll"])
            self.assertEqual(warning["button_text"], "UPDATE")
            self.assertTrue(warning["short"].startswith("NVIDIA DLSS DLLs are out of date."))
            warning = self.manager.warnings(results, "dlss", True)[0]
            self.assertEqual(warning["outdated"], ["nvngx_dlss.dll", "nvngx_dlssg.dll"])

        versions = {"nvngx_dlss.dll": (310, 9, 16, 0), "nvngx_dlssg.dll": (310, 9, 1, 0)}
        with mock.patch.object(dlls, "read_file_version", side_effect=lambda path: versions[Path(path).name]):
            results = self.manager.local_results()
            self.assertEqual(self.manager.warnings(results, "dlss", False), [])
            warning = self.manager.warnings(results, "dlss", True)[0]
            self.assertEqual(warning["outdated"], ["nvngx_dlssg.dll"])

        versions = {"nvngx_dlss.dll": (310, 9, 16, 0), "nvngx_dlssg.dll": (310, 9, 16, 0)}
        with mock.patch.object(dlls, "read_file_version", side_effect=lambda path: versions[Path(path).name]):
            results = self.manager.local_results()
            self.assertEqual(self.manager.warnings(results, "dlss", True), [])
            self.assertEqual(results["nvidia_dlss"]["status"]["version_text"], "310.9.16")
            self.assertFalse(results["nvidia_dlss"]["status"]["needs_update"])

    def test_unknown_version_is_reported_and_metadata_can_confirm(self):
        self.write("nvngx_dlss.dll")
        self.write("nvngx_dlssg.dll")
        with mock.patch.object(dlls, "read_file_version", return_value=None):
            results = self.manager.local_results()
            status = results["nvidia_dlss"]["status"]
            self.assertEqual(status["unknown"], ["nvngx_dlss.dll", "nvngx_dlssg.dll"])
            self.assertTrue(status["needs_update"])
            warning = self.manager.warnings(results, "dlss", True)[0]
            self.assertEqual(warning["outdated"], ["nvngx_dlss.dll", "nvngx_dlssg.dll"])
            self.manager._save_state({"schema": 1, "components": {"nvidia_dlss": {
                "version": "310.9.16",
                "files": {name: {"version": "310.9.16", "sha256": "0" * 64, "size": 1}
                          for name in ("nvngx_dlss.dll", "nvngx_dlssg.dll")}}}})
            results = self.manager.local_results()
            self.assertEqual(self.manager.warnings(results, "dlss", True), [])
            self.assertFalse(results["nvidia_dlss"]["status"]["needs_update"])

    def test_inactive_components_never_warn(self):
        results = self.manager.local_results()
        for upscaler, frame_gen in (("fsr1", False), ("fsr3", True), ("fsr4", False),
                                    ("fsr4lite", True), ("fsr4v07", False)):
            self.assertEqual(self.manager.warnings(results, upscaler, frame_gen), [])

    def test_xess_warning_uses_only_libxess(self):
        results = self.manager.local_results()
        warning = self.manager.warnings(results, "xess", False)[0]
        self.assertEqual(warning["component_id"], "intel_xess")
        self.assertEqual(warning["roles"], ["xess"])
        self.assertEqual(warning["missing"], ["libxess.dll"])
        self.assertEqual(warning["button_text"], "DOWNLOAD")
        self.assertEqual(self.manager.warnings(results, "xess", True)[0]["missing"], ["libxess.dll"])
        self.write("libxess.dll")
        with mock.patch.object(dlls, "read_file_version", return_value=(3, 0, 1, 0)):
            results = self.manager.local_results()
        warning = self.manager.warnings(results, "xess", False)[0]
        self.assertEqual(warning["outdated"], ["libxess.dll"])
        self.assertEqual(warning["button_text"], "UPDATE")
        with mock.patch.object(dlls, "read_file_version", return_value=(3, 0, 2, 0)):
            results = self.manager.local_results()
        self.assertEqual(self.manager.warnings(results, "xess", False), [])

    def test_xess_release_version_tolerates_lagging_dll_file_version(self):
        data = b"MZ" + b"x" * 64
        self.write("libxess.dll", data)
        self.manager._save_state({"schema": 1, "components": {"intel_xess": {
            "version": "3.0.2",
            "files": {"libxess.dll": {"version": "2.0.2.68",
                                      "sha256": sha256(data), "size": len(data)}}}}})
        with mock.patch.object(dlls, "read_file_version", return_value=(2, 0, 2, 68)):
            results = self.manager.local_results()
        status = results["intel_xess"]["status"]
        self.assertEqual(status["version_text"], "3.0.2")
        self.assertFalse(status["needs_update"])
        self.assertEqual(self.manager.warnings(results, "xess", False), [])
        self.assertEqual(self.manager.installed_release_version("intel_xess", "libxess.dll"),
                         (3, 0, 2))
        # A manually replaced DLL no longer matches the recorded checksum, so its real file
        # version is compared instead of trusting the stale release record.
        self.write("libxess.dll", data + b"manually replaced")
        with mock.patch.object(dlls, "read_file_version", return_value=(2, 0, 2, 68)):
            results = self.manager.local_results()
        warning = self.manager.warnings(results, "xess", False)[0]
        self.assertEqual(warning["outdated"], ["libxess.dll"])
        self.assertEqual(warning["button_text"], "UPDATE")

    def test_roles_and_component_selection(self):
        self.assertEqual(dlls.roles_for_selection("dlss", False), {"dlss"})
        self.assertEqual(dlls.roles_for_selection("dlss", True), {"dlss", "frame_gen"})
        self.assertEqual(dlls.roles_for_selection("dlss", "1"), {"dlss", "frame_gen"})
        self.assertEqual(dlls.roles_for_selection("dlss", "dlss"), {"dlss", "frame_gen"})
        # FSR 3 Frame Generation is built into the runtime; only DLSS Frame Generation needs
        # nvngx_dlssg.dll. A DLSS selection with FSR 3 FG must not ask for the frame_gen role.
        self.assertEqual(dlls.roles_for_selection("dlss", "2"), {"dlss"})
        self.assertEqual(dlls.roles_for_selection("dlss", "fsr3"), {"dlss"})
        self.assertEqual(dlls.roles_for_selection("fsr3", "2"), set())
        self.assertEqual(dlls.roles_for_selection("taa", "2"), set())
        self.assertEqual(dlls.roles_for_selection("xess", False), {"xess"})
        self.assertEqual(dlls.roles_for_selection("fsr4", True), set())
        self.assertEqual(dlls.roles_for_selection("fsr4lite", True), set())
        self.assertEqual(dlls.roles_for_selection("fsr4v07", True), set())
        self.assertEqual(dlls.roles_for_selection("off", False), set())
        self.assertEqual(self.manager.component_ids_for_roles({"dlss"}), ["nvidia_dlss"])
        self.assertEqual(self.manager.component_ids_for_roles({"frame_gen"}), ["nvidia_dlss"])
        self.assertEqual(self.manager.component_ids_for_roles({"xess"}), ["intel_xess"])
        self.assertEqual(self.manager.component_ids_for_roles({"dlss", "frame_gen"}),
                         ["nvidia_dlss"])
        self.assertEqual(self.manager.component_ids_for_roles({"dlss", "xess"}),
                         ["nvidia_dlss", "intel_xess"])
        self.assertEqual(self.manager.component_ids_for_roles({"fsr4"}), [])
        # The automatic check's role -> component mapping for each selected feature.
        self.assertEqual(self.manager.component_ids_for_roles(
            dlls.roles_for_selection("dlss", "1")), ["nvidia_dlss"])
        self.assertEqual(self.manager.component_ids_for_roles(
            dlls.roles_for_selection("xess", "0")), ["intel_xess"])
        self.assertEqual(self.manager.component_ids_for_roles(
            dlls.roles_for_selection("fsr4", "2")), [])
        self.assertEqual(self.manager.component_ids_for_roles(
            dlls.roles_for_selection("off", "0")), [])

    def test_local_results_cleans_stale_install_files(self):
        stale_new = self.out / ".nvngx_dlss.dll.1-deadbeef.new"
        stale_old = self.out / ".nvngx_dlss.dll.2-deadbeef.old"
        stale_new.write_bytes(b"stale-new")
        stale_old.write_bytes(b"MZold")
        self.manager.local_results()
        self.assertFalse(stale_new.exists())
        self.assertFalse(stale_old.exists())
        self.assertEqual((self.out / "nvngx_dlss.dll").read_bytes(), b"MZold")


class FakeGithubTests(unittest.TestCase):
    """Download/install through a loopback server mimicking GitHub's release API."""

    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.root = Path(self.folder.name) / "launcher-root"
        self.root.mkdir()
        self.site = Path(self.folder.name) / "site"
        self.site.mkdir()
        self.env = mock.patch.dict(os.environ, {dlls.ALLOW_LOCAL_ENV: "1"})
        self.env.start()
        self.server = LocalServer(self.site)
        self.server.__enter__()
        self.addCleanup(self.env.stop)
        self.addCleanup(self.server.__exit__, None, None, None)
        self.addCleanup(self.folder.cleanup)
        self.dll_a = dll_bytes(b"a")
        self.dll_b = dll_bytes(b"b")
        self.zip_a = dll_bytes(b"zip-a")
        self.zip_b = dll_bytes(b"zip-b")
        self.make_zip(self.site / "downloads" / "fake.zip", {
            "bin/libfake.dll": self.zip_a,
            "bin/libfake_fg.dll": self.zip_b,
        })
        self.write_site_file("raw/test/repo/v1.2.3/app.dll", self.dll_a)
        self.write_site_file("raw/test/repo/v1.2.3/app_fg.dll", self.dll_b)
        self.write_site_file("repos/test/repo/releases", json.dumps([{
            "tag_name": "v1.2.3", "draft": False, "prerelease": False, "assets": [],
        }]))
        zip_data = (self.site / "downloads" / "fake.zip").read_bytes()
        self.write_site_file("repos/test/ziprepo/releases", json.dumps([{
            "tag_name": "v2.0.0", "draft": False, "prerelease": False, "assets": [{
                "name": "Fake_SDK_2.0.0.zip",
                "browser_download_url": f"{self.server.base}/downloads/fake.zip",
                "size": len(zip_data),
                "digest": "sha256:" + sha256(zip_data),
            }],
        }]))
        self.manifest = {
            "schema": 1,
            "installed_dir": "gow3_pc/out",
            "components": [
                {
                    "id": "raw_files",
                    "title": "Raw files",
                    "mode": "loaded",
                    "files": ["app.dll", "app_fg.dll"],
                    "roles": {"dlss": ["app.dll"], "frame_gen": ["app.dll", "app_fg.dll"]},
                    "source": {
                        "type": "github_tag_files",
                        "repo": "test/repo",
                        "tag_pattern": r"^v(?P<version>\d+(?:\.\d+){1,3})$",
                        "paths": {"app.dll": "app.dll", "app_fg.dll": "app_fg.dll"},
                        "url_template": self.server.base + "/raw/{repo}/{tag}/{path}",
                        "verify_file_version": True,
                    },
                    "release": {
                        "version": "1.2.3", "tag": "v1.2.3",
                        "files": {
                            "app.dll": {
                                "url": f"{self.server.base}/raw/test/repo/v1.2.3/app.dll",
                                "size": len(self.dll_a), "sha256": sha256(self.dll_a),
                            },
                            "app_fg.dll": {
                                "url": f"{self.server.base}/raw/test/repo/v1.2.3/app_fg.dll",
                                "size": len(self.dll_b), "sha256": sha256(self.dll_b),
                            },
                        },
                    },
                },
                {
                    "id": "zip_files",
                    "title": "Zip files",
                    "mode": "loaded",
                    "files": ["libfake.dll", "libfake_fg.dll"],
                    "roles": {"xess": ["libfake.dll"]},
                    "source": {
                        "type": "github_release_zip",
                        "repo": "test/ziprepo",
                        "tag_pattern": r"^v(?P<version>\d+(?:\.\d+){1,3})$",
                        "asset_pattern": r"^Fake_SDK_(?P<version>\d+(?:\.\d+){1,3})\.zip$",
                        "members": {"libfake.dll": "libfake.dll", "libfake_fg.dll": "libfake_fg.dll"},
                    },
                    "release": {
                        "version": "2.0.0", "tag": "v2.0.0",
                        "url": f"{self.server.base}/downloads/fake.zip",
                        "size": len(zip_data), "sha256": sha256(zip_data),
                    },
                },
            ],
        }
        self.manager = dlls.DllManager(self.root, manifest=self.manifest)
        self.version = mock.patch.object(dlls, "read_file_version", side_effect=self.file_version)
        self.version.start()
        self.addCleanup(self.version.stop)
        self.out = self.root / "gow3_pc" / "out"

    def file_version(self, path):
        name = Path(path).name
        if name in ("app.dll", "app_fg.dll"):
            return (1, 2, 3, 0)
        if name in ("libfake.dll", "libfake_fg.dll"):
            return (2, 0, 0, 0)
        return None

    def write_site_file(self, relative, text):
        path = self.site / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(text, bytes):
            path.write_bytes(text)
        else:
            path.write_text(text, encoding="utf-8")

    @staticmethod
    def make_zip(path, entries):
        path.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as package:
            for name, data in entries.items():
                package.writestr(name, data)

    def test_remote_check_and_install_raw_files(self):
        with mock.patch.dict(os.environ, {dlls.API_ENV: self.server.base}):
            results = self.manager.check(timeout=5)
        result = results["raw_files"]
        self.assertIsNone(result["error"])
        self.assertEqual(result["candidate"]["origin"], "remote")
        self.assertEqual(result["candidate"]["version"], (1, 2, 3))
        self.assertEqual(result["status"]["missing"], ["app.dll", "app_fg.dll"])
        progress = []
        installed = self.manager.install("raw_files", candidate=result["candidate"],
                                         progress=lambda done, total: progress.append((done, total)))
        self.assertEqual(installed["version"], "1.2.3")
        self.assertEqual((self.out / "app.dll").read_bytes(), self.dll_a)
        self.assertEqual((self.out / "app_fg.dll").read_bytes(), self.dll_b)
        self.assertTrue(progress)
        self.assertFalse((self.root / "update").exists())
        # The successful check was cached: no network is needed to see the same latest version.
        local = self.manager.local_results()["raw_files"]
        self.assertEqual(local["candidate"]["origin"], "cache")
        self.assertEqual(local["candidate"]["version"], (1, 2, 3))
        self.assertFalse(local["status"]["needs_update"])
        self.assertEqual(self.manager.warnings(local_results := self.manager.local_results(), "dlss", True), [])
        self.assertEqual(local_results["raw_files"]["status"]["version_text"], "1.2.3")
        state = json.loads(self.manager.state_file().read_text(encoding="utf-8"))
        self.assertEqual(state["components"]["raw_files"]["files"]["app.dll"]["sha256"], sha256(self.dll_a))

    def test_check_limits_network_to_requested_components(self):
        calls = []
        real_fetch = dlls.fetch_json

        def spy(url, timeout):
            calls.append(url)
            return real_fetch(url, timeout)

        with mock.patch.dict(os.environ, {dlls.API_ENV: self.server.base}):
            results = self.manager.check(timeout=5, fetch_json_func=spy,
                                         component_ids=["raw_files"])
        self.assertEqual(len(calls), 1)
        self.assertIn("/repos/test/repo/releases", calls[0])
        self.assertNotIn("ziprepo", calls[0])
        self.assertIsNone(results["raw_files"]["error"])
        self.assertEqual(results["raw_files"]["candidate"]["origin"], "remote")
        # The component that was not requested keeps its local pinned status, with no network.
        self.assertIsNone(results["zip_files"]["error"])
        self.assertEqual(results["zip_files"]["candidate"]["origin"], "pinned")

    def test_check_limits_network_to_xess_component(self):
        calls = []
        real_fetch = dlls.fetch_json

        def spy(url, timeout):
            calls.append(url)
            return real_fetch(url, timeout)

        with mock.patch.dict(os.environ, {dlls.API_ENV: self.server.base}):
            results = self.manager.check(timeout=5, fetch_json_func=spy,
                                         component_ids=["zip_files"])
        self.assertEqual(len(calls), 1)
        self.assertIn("/repos/test/ziprepo/releases", calls[0])
        self.assertNotIn("/repos/test/repo/", calls[0])
        self.assertIsNone(results["zip_files"]["error"])
        self.assertEqual(results["zip_files"]["candidate"]["origin"], "remote")
        # The NVIDIA component was not requested: no network, local pinned status only.
        self.assertIsNone(results["raw_files"]["error"])
        self.assertEqual(results["raw_files"]["candidate"]["origin"], "pinned")

    def test_install_without_candidate_checks_only_that_component(self):
        calls = []
        real_fetch = dlls.fetch_json

        def spy(url, timeout):
            calls.append(url)
            return real_fetch(url, timeout)

        with mock.patch.dict(os.environ, {dlls.API_ENV: self.server.base}):
            installed = self.manager.install("raw_files", fetch_json_func=spy, timeout=5)
        self.assertEqual(installed["version"], "1.2.3")
        self.assertEqual(len(calls), 1)
        self.assertIn("/repos/test/repo/releases", calls[0])
        self.assertNotIn("ziprepo", calls[0])
        self.assertEqual((self.out / "app.dll").read_bytes(), self.dll_a)

    def test_check_rejects_unknown_component(self):
        with self.assertRaises(dlls.DllError):
            self.manager.check(use_network=False, component_ids=["not_a_component"])

    def test_remote_check_and_install_zip(self):
        with mock.patch.dict(os.environ, {dlls.API_ENV: self.server.base}):
            checked = self.manager.check(timeout=5)
        result = checked["zip_files"]
        self.assertIsNone(result["error"])
        self.assertEqual(result["candidate"]["kind"], "zip")
        self.assertEqual(result["candidate"]["sha256"], sha256((self.site / "downloads" / "fake.zip").read_bytes()))
        installed = self.manager.install("zip_files", candidate=result["candidate"])
        self.assertEqual(installed["version"], "2.0.0")
        self.assertEqual((self.out / "libfake.dll").read_bytes(), self.zip_a)
        self.assertEqual((self.out / "libfake_fg.dll").read_bytes(), self.zip_b)

    def test_sha256_mismatch_does_not_install(self):
        corrupt = bytearray(self.dll_a)
        corrupt[2] ^= 0xFF  # same size, different bytes: only the SHA-256 can catch this
        self.write_site_file("raw/test/repo/v1.2.3/app.dll", bytes(corrupt))
        with mock.patch.dict(os.environ, {dlls.API_ENV: self.server.base}):
            checked = self.manager.check(timeout=5)
        self.out.mkdir(parents=True, exist_ok=True)
        (self.out / "app.dll").write_bytes(b"MZold")
        with self.assertRaises(dlls.DllError) as caught:
            self.manager.install("raw_files", candidate=checked["raw_files"]["candidate"])
        self.assertIn("SHA-256", str(caught.exception))
        self.assertEqual((self.out / "app.dll").read_bytes(), b"MZold")
        self.assertFalse((self.out / "app_fg.dll").exists())

    def test_network_failure_falls_back_and_manual_zip(self):
        def failing(*args, **kwargs):
            raise OSError("offline test")

        checked = self.manager.check(timeout=1, fetch_json_func=failing)
        result = checked["raw_files"]
        self.assertIn("offline test", result["error"])
        self.assertEqual(result["candidate"]["origin"], "pinned")
        self.assertEqual(result["candidate"]["version"], (1, 2, 3))
        # The pinned official hash/size is still verified when installing offline.
        installed = self.manager.install("raw_files", candidate=result["candidate"])
        self.assertEqual(installed["version"], "1.2.3")
        self.assertEqual((self.out / "app.dll").read_bytes(), self.dll_a)
        self.assertEqual(self.manager.check(use_network=False)["raw_files"]["error"], None)

        # A local-only HTTP URL is rejected unless explicitly allowed.
        with mock.patch.dict(os.environ, {dlls.ALLOW_LOCAL_ENV: "0"}):
            with self.assertRaises(dlls.DllError):
                dlls.fetch_json(f"{self.server.base}/repos/test/repo/releases")
            self.assertFalse(dlls.allowed_url("http://example.com/x"))

    def test_manual_zip_install_and_bad_dll(self):
        archive = self.site / "downloads" / "fake.zip"
        zip_data = archive.read_bytes()
        manifest = {
            "schema": 1,
            "components": [{
                "id": "manual_files",
                "title": "Manual files",
                "mode": "builtin",
                "files": ["libfake.dll", "libfake_fg.dll"],
                "source": {
                    "type": "manual_zip",
                    "members": {"libfake.dll": "libfake.dll", "libfake_fg.dll": "libfake_fg.dll"},
                },
                "release": {"version": "2.0.0", "tag": "v2.0.0",
                            "url": f"{self.server.base}/downloads/fake.zip",
                            "size": len(zip_data), "sha256": sha256(zip_data)},
            }],
        }
        manager = dlls.DllManager(self.root, manifest=manifest)
        installed = manager.install_zip("manual_files", archive)
        self.assertEqual(installed["version"], "2.0.0")
        self.assertEqual((self.out / "libfake.dll").read_bytes(), self.zip_a)
        # A zip with non-DLL payload is rejected before anything is replaced.
        bad_zip = self.site / "downloads" / "bad.zip"
        self.make_zip(bad_zip, {"libfake.dll": b"not a dll", "libfake_fg.dll": b"also not"})
        bad_data = bad_zip.read_bytes()
        manifest["components"][0]["release"].update(
            {"url": f"{self.server.base}/downloads/bad.zip", "size": len(bad_data), "sha256": sha256(bad_data)})
        bad_manager = dlls.DllManager(self.root, manifest=manifest)
        before = (self.out / "libfake.dll").read_bytes()
        with self.assertRaises(dlls.DllError):
            bad_manager.install_zip("manual_files", bad_zip)
        self.assertEqual((self.out / "libfake.dll").read_bytes(), before)


class DownloadTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.root = Path(self.folder.name)
        self.addCleanup(self.folder.cleanup)

    def test_resumed_download_requires_valid_content_range(self):
        target = self.root / "file.bin"
        partial = target.with_name("file.bin.part")
        cases = (
            ("missing", {"Content-Length": "6"}, "Content-Range"),
            ("bad format", {"Content-Range": "bytes 4-x/10", "Content-Length": "6"},
             "Content-Range"),
            ("wrong start", {"Content-Range": "bytes 5-9/10", "Content-Length": "5"},
             "resumed the download at byte"),
            ("wrong total", {"Content-Range": "bytes 4-9/11", "Content-Length": "6"},
             "reports 11 bytes"),
            ("length mismatch", {"Content-Range": "bytes 4-9/10", "Content-Length": "5"},
             "Content-Range"),
        )
        for label, headers, fragment in cases:
            with self.subTest(label=label):
                partial.write_bytes(b"abcd")
                response = FakeResponse(206, headers, [b"efghij"])
                with mock.patch.object(dlls.urllib.request, "urlopen",
                                       return_value=response):
                    with self.assertRaises(dlls.DllError) as caught:
                        dlls.download_url("https://example.com/file.bin", target,
                                          expected_size=10)
                self.assertIn(fragment, str(caught.exception))
                self.assertFalse(target.exists())
        # A 206 answer to a full request (no Range header) is rejected too.
        partial.unlink()
        response = FakeResponse(206, {"Content-Range": "bytes 0-9/10", "Content-Length": "10"},
                                [b"abcdefghij"])
        with mock.patch.object(dlls.urllib.request, "urlopen", return_value=response):
            with self.assertRaises(dlls.DllError):
                dlls.download_url("https://example.com/file.bin", target, expected_size=10)

    def test_resumed_download_appends_after_valid_range(self):
        target = self.root / "file.bin"
        partial = target.with_name("file.bin.part")
        partial.write_bytes(b"abcd")
        response = FakeResponse(206, {"Content-Range": "bytes 4-9/10", "Content-Length": "6"},
                                [b"efghij"])
        with mock.patch.object(dlls.urllib.request, "urlopen", return_value=response):
            dlls.download_url("https://example.com/file.bin", target, expected_size=10)
        self.assertEqual(target.read_bytes(), b"abcdefghij")
        self.assertFalse(partial.exists())

    def test_retry_count_does_not_reset_after_partial_progress(self):
        target = self.root / "big.bin"
        calls = {"count": 0}
        chunk = b"x" * (1 << 20)

        def fake_urlopen(request, timeout=None):
            calls["count"] += 1
            if calls["count"] > 3:
                raise AssertionError("download retried past its attempt limit")
            return FakeResponse(200, {"Content-Length": str(2 << 20)},
                                [chunk, b"y" * (1 << 10)],
                                error=ConnectionError("connection dropped"))

        with mock.patch.object(dlls.urllib.request, "urlopen", side_effect=fake_urlopen):
            with self.assertRaises(dlls.DllError) as caught:
                dlls.download_url("https://example.com/big.bin", target, attempts=3,
                                  pause=0.01, timeout=1)
        self.assertIn("3 tries", str(caught.exception))
        self.assertEqual(calls["count"], 3)


class ArchiveAndAtomicTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.root = Path(self.folder.name)
        self.addCleanup(self.folder.cleanup)

    def make_zip(self, name, entries):
        path = self.root / name
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as package:
            for entry, data in entries.items():
                package.writestr(entry, data)
        return path

    def test_zip_slip_is_rejected_before_extracting(self):
        for index, entry in enumerate(("../evil.dll", "/tmp/evil.dll", "C:\\evil.dll", "a/../../evil.dll")):
            package = self.make_zip(f"bad{index}.zip", {entry: b"MZbad", "libgood.dll": b"MZgood"})
            dest = self.root / f"out{index}"
            with self.subTest(entry=entry), self.assertRaises(dlls.DllError):
                dlls.extract_zip_members(package, {"libgood.dll": "libgood.dll"}, dest)
            self.assertFalse(dest.exists())
            self.assertFalse((self.root / "evil.dll").exists())
            self.assertFalse((self.root / "tmp" / "evil.dll").exists())

    def test_zip_member_matching_and_errors(self):
        package = self.make_zip("good.zip", {"bin/libx.dll": b"MZx", "data.txt": b"x"})
        extracted = dlls.extract_zip_members(package, {"libx.dll": "libx.dll"}, self.root / "extract")
        self.assertEqual(extracted["libx.dll"].read_bytes(), b"MZx")
        with self.assertRaises(dlls.DllError):
            dlls.extract_zip_members(package, {"missing.dll": "missing.dll"}, self.root / "other")
        duplicate = self.make_zip("dup.zip", {"a/libx.dll": b"MZa", "b/libx.dll": b"MZb"})
        with self.assertRaises(dlls.DllError):
            dlls.extract_zip_members(duplicate, {"libx.dll": "libx.dll"}, self.root / "dup")
        with self.assertRaises(dlls.DllError):
            dlls.extract_zip_members(package, {"../evil.dll": "libx.dll"}, self.root / "evil")

    def test_atomic_install_replaces_and_rolls_back_on_lock(self):
        out = self.root / "out"
        out.mkdir()
        (out / "a.dll").write_bytes(b"old-a")
        (out / "b.dll").write_bytes(b"old-b")
        new_a = self.root / "new-a.dll"
        new_b = self.root / "new-b.dll"
        new_a.write_bytes(b"new-a")
        new_b.write_bytes(b"new-b")
        dlls.atomic_install(out, {"a.dll": new_a, "b.dll": new_b})
        self.assertEqual((out / "a.dll").read_bytes(), b"new-a")
        self.assertEqual((out / "b.dll").read_bytes(), b"new-b")
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["a.dll", "b.dll"])

        (out / "a.dll").write_bytes(b"old-a")
        (out / "b.dll").write_bytes(b"old-b")
        real_replace = os.replace
        failed = {"once": False}

        def locked_replace(source, target):
            if (not failed["once"] and str(source).endswith(".new")
                    and str(source).find("b.dll") >= 0 and str(target).endswith("b.dll")):
                failed["once"] = True
                raise PermissionError("another program has b.dll open")
            return real_replace(source, target)

        with mock.patch.object(dlls.os, "replace", side_effect=locked_replace):
            with self.assertRaises(dlls.DllError) as caught:
                dlls.atomic_install(out, {"a.dll": new_a, "b.dll": new_b})
        self.assertIn("Close the game", str(caught.exception))
        self.assertEqual((out / "a.dll").read_bytes(), b"old-a")
        self.assertEqual((out / "b.dll").read_bytes(), b"old-b")
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["a.dll", "b.dll"])

    def test_atomic_install_cleans_stale_temp_files(self):
        out = self.root / "out"
        out.mkdir()
        (out / "a.dll").write_bytes(b"old-a")
        (out / ".a.dll.1-deadbeef.new").write_bytes(b"stale-new")
        (out / ".a.dll.2-deadbeef.old").write_bytes(b"stale-old")
        (out / ".b.dll.3-deadbeef.old").write_bytes(b"recover-b")
        new_a = self.root / "new-a.dll"
        new_a.write_bytes(b"new-a")
        dlls.atomic_install(out, {"a.dll": new_a})
        self.assertEqual((out / "a.dll").read_bytes(), b"new-a")
        self.assertEqual((out / "b.dll").read_bytes(), b"recover-b")
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["a.dll", "b.dll"])

    def test_atomic_install_cleans_backup_left_by_failed_unlink(self):
        out = self.root / "out"
        out.mkdir()
        (out / "a.dll").write_bytes(b"old-a")
        new_a = self.root / "new-a.dll"
        new_a.write_bytes(b"new-a")
        real_unlink = Path.unlink

        def refusing_old(path, *args, **kwargs):
            if path.name.endswith(".old"):
                raise PermissionError("locked backup")
            return real_unlink(path, *args, **kwargs)

        with mock.patch.object(Path, "unlink", refusing_old):
            dlls.atomic_install(out, {"a.dll": new_a})
        self.assertEqual(len(list(out.glob(".a.dll.*.old"))), 1)
        self.assertEqual((out / "a.dll").read_bytes(), b"new-a")
        dlls.atomic_install(out, {"a.dll": new_a})
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["a.dll"])


if __name__ == "__main__":
    unittest.main()
