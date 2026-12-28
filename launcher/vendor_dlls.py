"""Vendor upscaler DLLs managed by the launcher: NVIDIA DLSS and Intel XeSS.

The launcher package ships our own gow3_dlss.dll bridge and AMD's official FidelityFX SDK
Vulkan FSR providers, but not the vendor DLLs it loads from NVIDIA/Intel (nvngx_dlss.dll,
nvngx_dlssg.dll, libxess.dll). This module reads launcher/vendor_dlls.json, checks the
installed files' Windows version resources, downloads official releases over HTTPS, verifies
their size and SHA-256 when the manifest or GitHub publishes one, validates every archive
entry (no zip-slip, no encrypted/symlink members), and swaps the files into gow3_pc/out with
backup/rollback so a failed or locked update leaves the old DLLs intact.

The manifest can be replaced for tests with UNCHARTED_VENDOR_DLLS_MANIFEST; local HTTP mock
servers on 127.0.0.1 are allowed only with UNCHARTED_VENDOR_DLLS_ALLOW_LOCAL=1, and
UNCHARTED_VENDOR_DLLS_API replaces https://api.github.com for mocked release lists.
"""
from __future__ import annotations

import fnmatch
import hashlib
import http.client
import json
import os
import posixpath
import re
import secrets
import shutil
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path

import tls_store

SCHEMA = 1
DEFAULT_INSTALLED_DIR = "gow3_pc/out"
MANIFEST_ENV = "UNCHARTED_VENDOR_DLLS_MANIFEST"
ALLOW_LOCAL_ENV = "UNCHARTED_VENDOR_DLLS_ALLOW_LOCAL"
API_ENV = "UNCHARTED_VENDOR_DLLS_API"
DEFAULT_API = "https://api.github.com"
MODE_LOADED = "loaded"
MODES = ("loaded", "builtin", "unsupported", "unused")
SOURCE_TYPES = ("github_tag_files", "github_release_zip", "manual_zip")
SAFE_NAME = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]*$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
MAX_ZIP_MEMBER_BYTES = 1 << 30  # 1 GiB: larger than any vendor upscaler DLL we install
USER_AGENT = "Uncharted-Launcher"


class DllError(Exception):
    """A DLL manifest, download, verification or install problem, shown to the player."""


# -- versions -------------------------------------------------------------------------------

def parse_version(text):
    """'v310.9.16' / '310,9,16,0' -> (310, 9, 16); None when it is not a version."""
    if not isinstance(text, str):
        return None
    value = text.strip()
    if value[:1] in ("v", "V"):
        value = value[1:]
    value = value.replace(",", ".")
    if not re.fullmatch(r"\d+(?:\.\d+){0,3}", value):
        return None
    return tuple(int(part) for part in value.split("."))


def compare_versions(first, second):
    """-1/0/1, padding missing parts with zero (310.9.16.0 == 310.9.16)."""
    a = tuple(first) + (0,) * max(0, 4 - len(first))
    b = tuple(second) + (0,) * max(0, 4 - len(second))
    return (a > b) - (a < b)


def versions_equal(first, second):
    return compare_versions(first, second) == 0


def version_text(version):
    """A readable version: drops a fourth zero component (310.9.16.0 -> 310.9.16)."""
    if not version:
        return ""
    parts = list(version)
    while len(parts) > 3 and parts[-1] == 0:
        parts.pop()
    return ".".join(str(part) for part in parts)


# -- URLs, files and Windows version resources ----------------------------------------------

def allowed_url(url):
    """HTTPS, or loopback HTTP only when tests explicitly allow a local mock server."""
    if not isinstance(url, str):
        return False
    parts = urllib.parse.urlsplit(url)
    if parts.scheme == "https" and parts.hostname:
        return True
    return (parts.scheme == "http" and parts.hostname in ("127.0.0.1", "localhost", "::1")
            and os.environ.get(ALLOW_LOCAL_ENV) == "1")


def _require_url(url, what):
    if not allowed_url(url):
        raise DllError(f"Refusing a non-HTTPS {what}: {url}")
    return url


def validate_filename(name):
    """A plain file name in the install folder (no directory, drive or '..')."""
    if not isinstance(name, str) or not SAFE_NAME.fullmatch(name) or name in (".", ".."):
        raise DllError(f"Unsafe file name in the DLL manifest: {name!r}")
    return name


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as source:
        while True:
            chunk = source.read(1 << 20)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def looks_like_dll(path):
    """A Windows PE image starts with 'MZ'."""
    try:
        with open(path, "rb") as source:
            return source.read(2) == b"MZ"
    except OSError:
        return False


def read_file_version(path):
    """The Windows file version of `path` as a tuple, or None (non-Windows, unreadable or no
    version resource).  Uses version.dll's fixed file info, as Explorer's Details tab does."""
    if os.name != "nt":
        return None
    try:
        import ctypes
        from ctypes import wintypes

        version = ctypes.WinDLL("version", use_last_error=True)
        version.GetFileVersionInfoSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
        version.GetFileVersionInfoSizeW.restype = wintypes.DWORD
        version.GetFileVersionInfoW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                                ctypes.c_void_p]
        version.GetFileVersionInfoW.restype = wintypes.BOOL
        version.VerQueryValueW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR,
                                           ctypes.POINTER(ctypes.c_void_p),
                                           ctypes.POINTER(wintypes.UINT)]
        version.VerQueryValueW.restype = wintypes.BOOL
        handle = wintypes.DWORD(0)
        size = version.GetFileVersionInfoSizeW(str(path), ctypes.byref(handle))
        if not size:
            return None
        buffer = ctypes.create_string_buffer(size)
        if not version.GetFileVersionInfoW(str(path), 0, size, buffer):
            return None
        pointer = ctypes.c_void_p()
        length = wintypes.UINT(0)
        if not version.VerQueryValueW(buffer, "\\", ctypes.byref(pointer), ctypes.byref(length)):
            return None
        if not pointer.value or length.value < 16:
            return None
        # VS_FIXEDFILEINFO: dwSignature, dwStrucVersion, dwFileVersionMS, dwFileVersionLS, ...
        fixed = (ctypes.c_uint32 * 4).from_address(pointer.value)
        ms, ls = int(fixed[2]), int(fixed[3])
        return (ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF)
    except Exception:
        return None


# -- manifest -------------------------------------------------------------------------------

def default_manifest_path():
    return Path(os.environ.get(MANIFEST_ENV) or Path(__file__).resolve().parent / "vendor_dlls.json")


def _validate_release(component, release, source, files):
    if not isinstance(release, dict):
        raise DllError(f"Component {component}: release must be an object")
    version = release.get("version")
    if parse_version(version) is None:
        raise DllError(f"Component {component}: release has no valid version: {version!r}")
    if "tag" in release and not isinstance(release["tag"], str):
        raise DllError(f"Component {component}: release tag must be a string")
    if source["type"] == "github_tag_files":
        specs = release.get("files")
        if not isinstance(specs, dict):
            raise DllError(f"Component {component}: release.files must be an object")
        for name in files:
            spec = specs.get(name)
            if not isinstance(spec, dict):
                raise DllError(f"Component {component}: release.files is missing {name}")
            _require_url(spec.get("url"), f"release URL for {component}")
            checksum = spec.get("sha256")
            if checksum is not None and (not isinstance(checksum, str)
                                         or not SHA256_RE.fullmatch(checksum.lower())):
                raise DllError(f"Component {component}: release.files.{name}.sha256 is invalid")
            size = spec.get("size")
            if size is not None and (not isinstance(size, int) or isinstance(size, bool) or size < 0):
                raise DllError(f"Component {component}: release.files.{name}.size is invalid")
    else:
        url = release.get("url")
        if url is not None:
            _require_url(url, f"release URL for {component}")
        elif source["type"] == "github_release_zip":
            raise DllError(f"Component {component}: release.url is required")
        checksum = release.get("sha256")
        if checksum is not None and (not isinstance(checksum, str)
                                     or not SHA256_RE.fullmatch(checksum.lower())):
            raise DllError(f"Component {component}: release.sha256 is invalid")
        size = release.get("size")
        if size is not None and (not isinstance(size, int) or isinstance(size, bool) or size < 0):
            raise DllError(f"Component {component}: release.size is invalid")
    return release


def validate_manifest(data):
    """Check a manifest dict and fill defaults; raises DllError with the offending field."""
    if not isinstance(data, dict):
        raise DllError("The DLL manifest must be a JSON object")
    if data.get("schema") != SCHEMA:
        raise DllError(f"Unsupported DLL manifest schema: {data.get('schema')!r}")
    installed_dir = data.get("installed_dir", DEFAULT_INSTALLED_DIR)
    if not isinstance(installed_dir, str) or not installed_dir:
        raise DllError("The DLL manifest installed_dir is invalid")
    installed_parts = Path(installed_dir.replace("\\", "/")).parts
    if (Path(installed_dir).is_absolute() or ".." in installed_parts or ":" in installed_dir
            or installed_dir.startswith(("/", "\\"))):
        raise DllError(f"The DLL manifest installed_dir must be a relative folder: {installed_dir!r}")
    components = data.get("components")
    if not isinstance(components, list) or not components:
        raise DllError("The DLL manifest must list components")
    seen_components = set()
    seen_files = set()
    for raw in components:
        if not isinstance(raw, dict):
            raise DllError("Each DLL manifest component must be an object")
        component_id = raw.get("id")
        if (not isinstance(component_id, str) or not re.fullmatch(r"[a-z][a-z0-9_]*", component_id)
                or component_id in seen_components):
            raise DllError(f"Invalid or duplicate DLL component id: {component_id!r}")
        seen_components.add(component_id)
        if not isinstance(raw.get("title"), str) or not raw["title"].strip():
            raise DllError(f"Component {component_id}: title is required")
        mode = raw.get("mode")
        if mode not in MODES:
            raise DllError(f"Component {component_id}: mode must be one of {', '.join(MODES)}")
        files = raw.get("files")
        if not isinstance(files, list) or not files:
            raise DllError(f"Component {component_id}: files must be a non-empty list")
        for name in files:
            validate_filename(name)
            if name in seen_files:
                raise DllError(f"File {name} is listed by more than one DLL component")
            seen_files.add(name)
        if len(set(files)) != len(files):
            raise DllError(f"Component {component_id}: files contains duplicates")
        roles = raw.get("roles", {})
        if not isinstance(roles, dict):
            raise DllError(f"Component {component_id}: roles must be an object")
        for role, names in roles.items():
            if not isinstance(role, str) or not role or not isinstance(names, list) or not names:
                raise DllError(f"Component {component_id}: role {role!r} must list its files")
            for name in names:
                if name not in files:
                    raise DllError(f"Component {component_id}: role {role} names unknown file {name}")
        if "notes" in raw and not isinstance(raw["notes"], str):
            raise DllError(f"Component {component_id}: notes must be a string")
        source = raw.get("source")
        if not isinstance(source, dict):
            raise DllError(f"Component {component_id}: source must be an object")
        source_type = source.get("type")
        if source_type not in SOURCE_TYPES:
            raise DllError(f"Component {component_id}: unknown source type {source_type!r}")
        if source_type in ("github_tag_files", "github_release_zip"):
            repo = source.get("repo")
            if not isinstance(repo, str) or not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repo):
                raise DllError(f"Component {component_id}: source.repo must be owner/name")
            if source_type == "github_tag_files":
                tag_re = source.get("tag_pattern")
                try:
                    re.compile(tag_re)
                except (TypeError, re.error) as error:
                    raise DllError(f"Component {component_id}: invalid tag_pattern: {error}") from error
                paths = source.get("paths")
                if not isinstance(paths, dict) or set(paths) != set(files):
                    raise DllError(f"Component {component_id}: source.paths must map every file")
                for name, path in paths.items():
                    if (not isinstance(path, str) or not path or path.startswith("/") or "\\" in path
                            or ".." in path.split("/") or "\x00" in path):
                        raise DllError(f"Component {component_id}: unsafe source path for {name}: {path!r}")
                template = source.get("url_template")
                if not isinstance(template, str) or any(token not in template for token in ("{repo}", "{tag}", "{path}")):
                    raise DllError(f"Component {component_id}: url_template needs {{repo}}, {{tag}} and {{path}}")
                try:
                    sample = template.format(repo=repo, tag="v0.0.1", path=next(iter(paths.values())))
                except (KeyError, IndexError) as error:
                    raise DllError(f"Component {component_id}: invalid url_template: {error}") from error
                _require_url(sample, f"source URL for {component_id}")
            else:
                tag_re = source.get("tag_pattern")
                try:
                    re.compile(tag_re)
                except (TypeError, re.error) as error:
                    raise DllError(f"Component {component_id}: invalid tag_pattern: {error}") from error
                asset_re = source.get("asset_pattern")
                try:
                    re.compile(asset_re)
                except (TypeError, re.error) as error:
                    raise DllError(f"Component {component_id}: invalid asset_pattern: {error}") from error
                members = source.get("members")
                if not isinstance(members, dict) or set(members) != set(files):
                    raise DllError(f"Component {component_id}: source.members must map every file")
                for name, pattern in members.items():
                    if not isinstance(pattern, str) or not pattern or ".." in pattern.split("/"):
                        raise DllError(f"Component {component_id}: invalid archive member pattern for {name}")
        else:  # manual_zip
            members = source.get("members")
            if not isinstance(members, dict) or set(members) != set(files):
                raise DllError(f"Component {component_id}: source.members must map every file")
            for name, pattern in members.items():
                if not isinstance(pattern, str) or not pattern or ".." in pattern.split("/"):
                    raise DllError(f"Component {component_id}: invalid archive member pattern for {name}")
        if "verify_file_version" in source and not isinstance(source["verify_file_version"], bool):
            raise DllError(f"Component {component_id}: verify_file_version must be true or false")
        version_source = source.get("version_source", "file")
        if version_source not in ("file", "release"):
            raise DllError(f"Component {component_id}: version_source must be file or release")
        release = raw.get("release")
        if release is not None:
            _validate_release(component_id, release, source, files)
        elif mode == MODE_LOADED:
            raise DllError(f"Component {component_id}: a loaded component needs a pinned release for offline fallback")
    return data


def load_manifest(path=None):
    manifest_path = Path(path) if path else default_manifest_path()
    try:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
    except OSError as error:
        raise DllError(f"Could not read the DLL manifest {manifest_path}: {error}") from error
    except ValueError as error:
        raise DllError(f"The DLL manifest {manifest_path} is not valid JSON: {error}") from error
    return validate_manifest(data)


def pinned_candidate(component):
    """The manifest's built-in (offline) release for a component, or None."""
    release = component.get("release")
    if not release:
        return None
    source = component["source"]
    source_type = source["type"]
    version = parse_version(release["version"])
    if version is None:
        raise DllError(f"Component {component['id']}: release version is invalid")
    if source_type == "github_tag_files":
        files = {}
        for name in component["files"]:
            spec = release.get("files", {}).get(name)
            if not isinstance(spec, dict):
                raise DllError(f"Component {component['id']}: release is missing {name}")
            checksum = spec.get("sha256")
            files[name] = {"url": spec["url"], "size": spec.get("size"),
                           "sha256": checksum.lower() if checksum else None}
        return {"component": component["id"], "kind": "files", "version": version,
                "tag": release.get("tag"), "origin": "pinned", "files": files,
                "verify_file_version": bool(source.get("verify_file_version", False)),
                "version_source": source.get("version_source", "file")}
    checksum = release.get("sha256")
    return {"component": component["id"],
            "kind": "zip" if source_type == "github_release_zip" else "manual",
            "version": version, "tag": release.get("tag"), "origin": "pinned",
            "url": release.get("url"), "size": release.get("size"),
            "sha256": checksum.lower() if checksum else None,
            "members": dict(source.get("members", {})),
            "verify_file_version": bool(source.get("verify_file_version", False)),
            "version_source": source.get("version_source", "file")}


# -- GitHub releases ------------------------------------------------------------------------

def _api_url(source):
    base = (os.environ.get(API_ENV) or DEFAULT_API).rstrip("/")
    return f"{base}/repos/{source['repo']}/releases?per_page=20"


def fetch_json(url, timeout=15):
    _require_url(url, "address")
    request = urllib.request.Request(url, headers={"Accept": "application/vnd.github+json",
                                                   "User-Agent": USER_AGENT})
    try:
        with tls_store.urlopen(request, timeout=timeout) as response:
            data = response.read(8 << 20)
    except tls_store.TlsError as error:
        raise DllError(str(error)) from error
    return json.loads(data.decode("utf-8"))


def select_remote_candidate(component, releases):
    """The newest non-draft, non-prerelease release matching the component's source."""
    if not isinstance(releases, list):
        raise DllError("The GitHub release list is not a list")
    source = component["source"]
    tag_re = re.compile(source["tag_pattern"])
    asset_re = re.compile(source["asset_pattern"]) if source["type"] == "github_release_zip" else None
    best = None
    for release in releases:
        if not isinstance(release, dict) or release.get("draft") or release.get("prerelease"):
            continue
        tag = release.get("tag_name")
        if not isinstance(tag, str):
            continue
        match = tag_re.fullmatch(tag)
        if not match:
            continue
        groups = match.groupdict()
        version = parse_version(groups.get("version") or
                                (match.group(1) if match.groups() else tag))
        if version is None:
            continue
        if source["type"] == "github_tag_files":
            files = {}
            for name, path in source["paths"].items():
                files[name] = {"url": source["url_template"].format(repo=source["repo"], tag=tag,
                                                                    path=path),
                               "size": None, "sha256": None}
            candidate = {"component": component["id"], "kind": "files", "version": version,
                         "tag": tag, "origin": "remote", "files": files,
                         "verify_file_version": bool(source.get("verify_file_version", False)),
                         "version_source": source.get("version_source", "file")}
        else:
            asset = None
            for item in release.get("assets") or []:
                if (isinstance(item, dict) and isinstance(item.get("name"), str)
                        and asset_re.fullmatch(item["name"])):
                    asset = item
                    break
            if asset is None:
                continue
            url = asset.get("browser_download_url")
            if not isinstance(url, str) or not allowed_url(url):
                continue
            digest = asset.get("digest") or ""
            checksum = digest[7:].lower() if isinstance(digest, str) and digest.lower().startswith("sha256:") else None
            size = asset.get("size")
            candidate = {"component": component["id"], "kind": "zip", "version": version,
                         "tag": tag, "origin": "remote", "url": url,
                         "size": size if isinstance(size, int) and not isinstance(size, bool) else None,
                         "sha256": checksum, "members": dict(source.get("members", {})),
                         "verify_file_version": bool(source.get("verify_file_version", False)),
                         "version_source": source.get("version_source", "file")}
        if best is None or compare_versions(version, best["version"]) > 0:
            best = candidate
    return best


# -- downloads and archives -----------------------------------------------------------------

def _network_error_text(error):
    text = str(error) or error.__class__.__name__
    return text


def download_url(url, target, *, progress=None, cancelled=None, timeout=60, attempts=3,
                 expected_size=None, expected_sha256=None, pause=0.5):
    """Download `url` to `target` through a `.part` file (resuming with HTTP Range when the
    server supports it), then verify the size and SHA-256 and atomically move it in place."""
    _require_url(url, "download")
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    partial = target.with_name(target.name + ".part")
    failures = 0
    while True:
        done = partial.stat().st_size if partial.exists() else 0
        if expected_size is not None and done > expected_size:
            partial.unlink(missing_ok=True)
            done = 0
        headers = {"User-Agent": USER_AGENT}
        if done:
            headers["Range"] = f"bytes={done}-"
        request = urllib.request.Request(url, headers=headers)
        total = expected_size
        try:
            with tls_store.urlopen(request, timeout=timeout) as response:
                status = getattr(response, "status", 200)
                if done and status != 206:
                    done = 0  # the range was ignored: start over
                elif done:
                    # A partial response must start exactly at the requested byte and say how
                    # large the complete file is; otherwise the appended bytes would corrupt it.
                    content_range = response.headers.get("Content-Range")
                    parsed = _parse_content_range(content_range)
                    if parsed is None:
                        raise DllError("The server sent an invalid Content-Range for a resumed "
                                       f"download: {content_range!r}")
                    range_start, range_end, range_total = parsed
                    if range_start != done:
                        raise DllError(f"The server resumed the download at byte {range_start}, "
                                       f"not {done}: not installed.")
                    if range_total is None:
                        if expected_size is None:
                            raise DllError("The server did not say how large the resumed "
                                           "download is: not installed.")
                        total = expected_size
                    else:
                        if expected_size is not None and range_total != expected_size:
                            raise DllError(f"The server reports {range_total} bytes for the "
                                           f"download, expected {expected_size}: not installed.")
                        total = range_total
                    length = response.headers.get("Content-Length")
                    if (length and length.isdigit()
                            and int(length) != range_end - range_start + 1):
                        raise DllError("The server's Content-Range and Content-Length disagree: "
                                       "not installed.")
                elif status == 206:
                    raise DllError("The server sent a partial response to a full download: "
                                   "not installed.")
                if total is None:
                    length = response.headers.get("Content-Length")
                    if length and length.isdigit():
                        total = done + int(length)
                mode = "ab" if done else "wb"
                with partial.open(mode) as out:
                    if not done:
                        out.truncate(0)
                    while True:
                        if cancelled and cancelled():
                            raise DllError("Download cancelled.")
                        chunk = response.read(1 << 16)
                        if not chunk:
                            break
                        out.write(chunk)
                        done += len(chunk)
                        if expected_size is not None and done > expected_size:
                            raise DllError(f"The download is larger than expected ({done} bytes, "
                                           f"expected {expected_size}).")
                        if progress:
                            progress(done, total or 0)
                if expected_size is not None and done < expected_size:
                    raise ConnectionError(f"the connection closed after {done} of {expected_size} bytes")
                if expected_size is None and total is not None and done < total:
                    raise ConnectionError(f"the connection closed after {done} of {total} bytes")
                break
        except urllib.error.HTTPError as error:
            if error.code in (400, 401, 403, 404, 410):
                raise DllError(f"Download failed (HTTP {error.code}) for {url}") from error
            failures += 1
            if failures >= attempts:
                raise DllError(f"Download failed after {attempts} tries: {error}") from error
            time.sleep(min(pause * failures, 5.0))
        except DllError:
            raise
        except tls_store.TlsError as error:
            raise DllError(str(error)) from error
        except (OSError, http.client.HTTPException, ConnectionError) as error:
            failures += 1
            if failures >= attempts:
                raise DllError(f"Download failed after {attempts} tries: "
                               f"{_network_error_text(error)}") from error
            time.sleep(min(pause * failures, 5.0))
    if expected_size is not None and done != expected_size:
        partial.unlink(missing_ok=True)
        raise DllError(f"The download is incomplete ({done} of {expected_size} bytes).")
    if expected_sha256:
        digest = sha256_file(partial)
        if digest != expected_sha256.lower():
            partial.unlink(missing_ok=True)
            raise DllError("The download does not match the expected SHA-256: not installed.")
    os.replace(partial, target)
    return target


def _parse_content_range(value):
    """'bytes 100-109/200' -> (100, 109, 200); the complete length may be '*'.  None when
    invalid, so a resumed download cannot silently append bytes from another range."""
    if not isinstance(value, str):
        return None
    match = re.fullmatch(r"bytes\s+(\d+)-(\d+)/(\d+|\*)", value.strip(), re.IGNORECASE)
    if match is None:
        return None
    start, end = int(match.group(1)), int(match.group(2))
    total = None if match.group(3) == "*" else int(match.group(3))
    if end < start or (total is not None and end >= total):
        return None
    return start, end, total


def validate_zip_entries(names):
    """Reject an archive that holds traversal paths, absolute paths or duplicate files."""
    seen = set()
    for raw in names:
        if not isinstance(raw, str) or not raw:
            raise DllError("The archive holds an invalid entry name.")
        name = raw.replace("\\", "/")
        if "\x00" in name:
            raise DllError(f"The archive holds an invalid entry name: {raw!r}")
        if name.startswith("/") or re.match(r"^[A-Za-z]:", name):
            raise DllError(f"The archive holds an absolute path: {raw}")
        if any(part == ".." for part in name.split("/")):
            raise DllError(f"The archive holds a path outside its folder (zip-slip): {raw}")
        normalized = posixpath.normpath(name)
        if normalized.startswith("../") or normalized == ".." or normalized.startswith("/"):
            raise DllError(f"The archive holds a path outside its folder (zip-slip): {raw}")
        if not name.endswith("/"):
            if normalized in seen:
                raise DllError(f"The archive holds the same file twice: {raw}")
            seen.add(normalized)


def _member_matches(pattern, member_name):
    pattern = pattern.replace("\\", "/")
    member_name = member_name.replace("\\", "/")
    if "/" not in pattern and "*" not in pattern and "?" not in pattern:
        return posixpath.basename(member_name).lower() == pattern.lower()
    return fnmatch.fnmatch(member_name.lower(), pattern.lower())


def extract_zip_members(archive, members, dest_dir, *, cancelled=None,
                        max_member_bytes=MAX_ZIP_MEMBER_BYTES):
    """Extract only `members` (local file name -> member name/pattern) from `archive` into
    `dest_dir`, validating every entry of the archive first.  Returns local name -> path."""
    archive = Path(archive)
    dest_dir = Path(dest_dir)
    if not isinstance(members, dict) or not members:
        raise DllError("No archive members are configured for this component.")
    try:
        package = zipfile.ZipFile(archive)
    except (OSError, zipfile.BadZipFile) as error:
        raise DllError(f"Could not open the downloaded archive {archive.name}: {error}") from error
    with package:
        infos = package.infolist()
        names = [info.filename for info in infos]
        validate_zip_entries(names)
        lookup = {}
        for info in infos:
            normalized = info.filename.replace("\\", "/")
            if info.is_dir() or normalized.endswith("/"):
                continue
            lookup.setdefault(normalized, info)
        dest_dir.mkdir(parents=True, exist_ok=True)
        staged = {}
        for local_name, pattern in members.items():
            validate_filename(local_name)
            matches = [name for name in lookup if _member_matches(pattern, name)]
            if not matches:
                raise DllError(f"The archive does not contain {pattern} (needed for {local_name}).")
            if len(matches) > 1:
                raise DllError(f"The archive holds more than one entry matching {pattern}: "
                               + ", ".join(sorted(matches)[:5]))
            info = lookup[matches[0]]
            if info.flag_bits & 0x1:
                raise DllError(f"The archive entry {info.filename} is encrypted: not installed.")
            if ((info.external_attr >> 16) & 0o170000) == 0o120000:
                raise DllError(f"The archive entry {info.filename} is a symbolic link: not installed.")
            if info.file_size > max_member_bytes:
                raise DllError(f"The archive entry {info.filename} is too large "
                               f"({info.file_size} bytes): not installed.")
            dest = dest_dir / local_name
            written = 0
            try:
                with package.open(info) as source, dest.open("wb") as out:
                    while True:
                        if cancelled and cancelled():
                            raise DllError("Extraction cancelled.")
                        chunk = source.read(1 << 20)
                        if not chunk:
                            break
                        written += len(chunk)
                        if written > max_member_bytes:
                            raise DllError(f"The archive entry {info.filename} is too large: not installed.")
                        out.write(chunk)
            except (OSError, RuntimeError, zipfile.BadZipFile) as error:
                raise DllError(f"Could not extract {info.filename}: {error}") from error
            staged[local_name] = dest
        return staged


# -- atomic install and state ---------------------------------------------------------------

_TEMP_INSTALL = re.compile(r"^\.(.+)\.[0-9]+-[0-9a-f]{8}\.(new|old)$")


def cleanup_stale_installs(out_dir):
    """Clean leftover `.new` copies and `.old` backups from an interrupted install.  An `.old`
    backup whose target is missing is restored, so a crash between moving the old DLL aside and
    placing the new one does not lose the installed DLL.  Best effort: a locked file is left for
    the next call."""
    out_dir = Path(out_dir)
    if not out_dir.is_dir():
        return
    for path in list(out_dir.iterdir()):
        match = _TEMP_INSTALL.fullmatch(path.name)
        if match is None or not path.is_file():
            continue
        name, kind = match.group(1), match.group(2)
        try:
            validate_filename(name)
        except DllError:
            continue
        target = out_dir / name
        try:
            if kind == "old" and not target.exists():
                os.replace(path, target)
            else:
                path.unlink(missing_ok=True)
        except OSError:
            pass


def atomic_install(out_dir, files):
    """Replace each file in `files` (name -> prepared source path) in `out_dir`, keeping the
    old copies aside until all replacements succeeded.  On any failure the old files are put
    back and the prepared copies removed, so a locked DLL never leaves a half update."""
    out_dir = Path(out_dir)
    if not isinstance(files, dict) or not files:
        raise DllError("No files were prepared for installation.")
    for name in files:
        validate_filename(name)
    try:
        out_dir.mkdir(parents=True, exist_ok=True)
    except OSError as error:
        raise DllError(f"Could not create the DLL folder {out_dir}: {error}") from error
    cleanup_stale_installs(out_dir)
    token = f"{os.getpid()}-{secrets.token_hex(4)}"
    prepared = []
    backups = []
    placed = []
    try:
        for name, source in files.items():
            source = Path(source)
            if not source.is_file():
                raise DllError(f"The prepared file is missing: {source}")
            new = out_dir / f".{name}.{token}.new"
            prepared.append((name, new, out_dir / name))
            shutil.copyfile(source, new)
        for name, new, target in prepared:
            backup = out_dir / f".{name}.{token}.old"
            had_old = target.exists()
            if had_old:
                os.replace(target, backup)
                backups.append((target, backup))
            try:
                os.replace(new, target)
                placed.append(target)
            except OSError:
                if had_old and backup.exists():
                    try:
                        os.replace(backup, target)
                    except OSError:
                        pass
                    else:
                        try:
                            backups.remove((target, backup))
                        except ValueError:
                            pass
                raise
    except Exception as error:
        for target in reversed(placed):
            try:
                target.unlink(missing_ok=True)
            except OSError:
                pass
        for target, backup in reversed(backups):
            if backup.exists():
                try:
                    os.replace(backup, target)
                except OSError:
                    pass
        for _, new, _ in prepared:
            try:
                new.unlink(missing_ok=True)
            except OSError:
                pass
        if isinstance(error, DllError):
            raise
        raise DllError(f"Could not replace the DLLs in {out_dir}: {error}. Close the game or any "
                       "program using them and try again.") from error
    else:
        for _, backup in backups:
            try:
                backup.unlink(missing_ok=True)
            except OSError:
                pass
    finally:
        for _, new, _ in prepared:
            try:
                new.unlink(missing_ok=True)
            except OSError:
                pass


def _verify_staged(path, name, candidate, expected_sha256=None, expected_size=None):
    """Check a downloaded file before it is installed; returns (sha256, file version tuple)."""
    path = Path(path)
    if not path.is_file():
        raise DllError(f"The package is missing {name}: not installed.")
    size = path.stat().st_size
    if expected_size is not None and size != expected_size:
        raise DllError(f"{name} is {size} bytes, expected {expected_size}: not installed.")
    digest = sha256_file(path)
    if expected_sha256 and digest != expected_sha256.lower():
        raise DllError(f"{name} does not match the expected SHA-256 (corrupt or not the official "
                       "file): not installed.")
    if name.lower().endswith(".dll") and not looks_like_dll(path):
        raise DllError(f"{name} is not a Windows DLL: not installed.")
    actual_version = read_file_version(path)
    if candidate.get("verify_file_version"):
        expected = candidate.get("version")
        if actual_version is None:
            if not expected_sha256:
                raise DllError(f"{name} has no readable Windows file version, so it cannot be "
                               f"verified as version {version_text(expected)}: not installed.")
        elif expected and not versions_equal(actual_version, expected):
            raise DllError(f"{name} reports version {version_text(actual_version)}, expected "
                           f"{version_text(expected)}: not installed.")
    return digest, actual_version


# -- manager --------------------------------------------------------------------------------

def _read_json(path):
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _write_json(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    try:
        temporary.write_text(json.dumps(data, indent=2), encoding="utf-8")
        os.replace(temporary, path)
    finally:
        try:
            temporary.unlink(missing_ok=True)
        except OSError:
            pass


def _serialize_candidate(candidate):
    data = dict(candidate)
    data["version"] = list(candidate["version"])
    return data


def _deserialize_candidate(data):
    if not isinstance(data, dict):
        return None
    candidate = dict(data)
    version = candidate.get("version")
    if isinstance(version, list) and version and all(isinstance(part, int) and part >= 0 for part in version):
        candidate["version"] = tuple(version)
    elif isinstance(version, str):
        candidate["version"] = parse_version(version)
    else:
        return None
    if not candidate.get("version") or candidate.get("kind") not in ("files", "zip", "manual"):
        return None
    candidate["origin"] = "cache"
    return candidate


def roles_for_selection(upscaler, frame_gen=False):
    """The manifest roles a selected upscaler and frame-generation setting needs."""
    roles = set()
    if upscaler == "dlss":
        roles.add("dlss")
        if frame_gen in (True, "1", "dlss", 1):
            roles.add("frame_gen")
    elif upscaler == "xess":
        roles.add("xess")
    return roles


class DllManager:
    """Manages the components of one manifest for a launcher root (the folder holding gow3_pc)."""

    def __init__(self, root, manifest_path=None, manifest=None):
        self.root = Path(root)
        self.manifest = (validate_manifest(manifest) if manifest is not None
                         else load_manifest(manifest_path))
        self.out_dir = self.root / self.manifest.get("installed_dir", DEFAULT_INSTALLED_DIR)
        self._components = self.manifest["components"]
        self._by_id = {component["id"]: component for component in self._components}
        self.user_dir = self.root / "analysis" / "uncharted-user"

    def component(self, component_id):
        try:
            return self._by_id[component_id]
        except KeyError as error:
            raise DllError(f"Unknown DLL component: {component_id}") from error

    def component_ids(self):
        return [component["id"] for component in self._components]

    def components(self):
        """The manifest's components, in display order."""
        return list(self._components)

    def component_ids_for_roles(self, roles):
        """Loaded components that provide any of `roles`, in manifest order."""
        wanted = set(roles)
        return [component["id"] for component in self._components
                if component["mode"] == MODE_LOADED
                and wanted & set((component.get("roles") or {}).keys())]

    def state_file(self):
        return self.user_dir / "vendor-dlls.json"

    def cache_file(self):
        return self.user_dir / "vendor-dlls-cache.json"

    def _load_state(self):
        data = _read_json(self.state_file())
        components = data.get("components")
        return data if isinstance(components, dict) else {"schema": SCHEMA, "components": {}}

    def _save_state(self, state):
        _write_json(self.state_file(), state)

    def _load_cache(self):
        data = _read_json(self.cache_file())
        components = data.get("components")
        return components if isinstance(components, dict) else {}

    def _save_cache(self, components):
        _write_json(self.cache_file(), {"schema": SCHEMA, "components": components})

    def _cached_candidate(self, component, cache):
        candidate = _deserialize_candidate(cache.get(component["id"]))
        if candidate is None or candidate.get("component") != component["id"]:
            return None
        # Cached candidates written before a manifest gained version_source keep working.
        candidate["version_source"] = component["source"].get("version_source", "file")
        return candidate

    def _prefer(self, cached, pinned):
        if cached and pinned:
            return cached if compare_versions(cached["version"], pinned["version"]) >= 0 else pinned
        return cached or pinned

    def pinned_candidate(self, component_id):
        return pinned_candidate(self.component(component_id))

    def installed_release_version(self, component_id, name):
        """Release/SDK version for an installed file whose source identifies the release
        rather than the embedded DLL file version. Returns None unless the installed file
        still matches the checksum recorded by the launcher."""
        component = self.component(component_id)
        if component["source"].get("version_source") != "release":
            return None
        state = self._load_state().get("components", {}).get(component_id) or {}
        records = state.get("files") or {}
        record = records.get(name) if isinstance(records, dict) else None
        path = self.out_dir / name
        if not isinstance(record, dict) or not record.get("sha256") or not path.is_file():
            return None
        try:
            if sha256_file(path) != record["sha256"]:
                return None
        except OSError:
            return None
        return parse_version(state.get("version")) or parse_version(record.get("version"))

    def status(self, component, candidate, metadata=None):
        """Installed state and per-file versions/outdated flags for one component."""
        if metadata is None:
            metadata = self._load_state().get("components", {})
        component_record = metadata.get(component["id"], {}) if isinstance(metadata, dict) else {}
        records = component_record.get("files", {}) if isinstance(component_record, dict) else {}
        latest = candidate.get("version") if candidate else None
        release_versioned = (
            (candidate or {}).get("version_source") == "release"
            or component["source"].get("version_source") == "release")
        recorded_release = (
            parse_version(component_record.get("version"))
            if isinstance(component_record, dict) else None)
        files = {}
        missing = []
        outdated = []
        unknown = []
        for name in component["files"]:
            path = self.out_dir / name
            exists = path.is_file()
            actual = read_file_version(path) if exists else None
            record = records.get(name) if isinstance(records, dict) else None
            recorded = parse_version(record.get("version")) if isinstance(record, dict) and record.get("version") else None
            if exists and release_versioned and isinstance(record, dict) and record.get("sha256"):
                # Some SDK archives embed a lower DLL file version than the release that ships
                # them (Intel XeSS SDK 3.0.2's libxess.dll reports 2.0.2.68), so identify the
                # installed SDK release by the recorded file checksum instead of that DLL field.
                try:
                    same_file = sha256_file(path) == record["sha256"]
                except OSError:
                    same_file = False
                current = (recorded_release or recorded) if same_file else actual
            else:
                current = actual if actual is not None else (recorded if exists else None)
            is_outdated = False
            is_unknown = False
            if exists and latest is not None:
                if current is None:
                    is_unknown = True
                elif compare_versions(current, latest) < 0:
                    is_outdated = True
            files[name] = {"exists": exists, "version": current,
                           "version_text": version_text(current) if current else None,
                           "outdated": is_outdated, "unknown": is_unknown}
            if not exists:
                missing.append(name)
            elif is_outdated:
                outdated.append(name)
            elif is_unknown:
                unknown.append(name)
        versions = [files[name]["version"] for name in component["files"]
                    if files[name]["exists"] and files[name]["version"] is not None]
        installed_version = versions[0] if versions else None
        if versions and any(not versions_equal(item, installed_version) for item in versions):
            installed_version = max(versions, key=lambda item: item + (0,) * (4 - len(item)))
        installed = not missing
        return {
            "id": component["id"],
            "mode": component["mode"],
            "files": files,
            "installed": installed,
            "missing": missing,
            "outdated": bool(outdated),
            "outdated_files": outdated,
            "unknown": unknown,
            "needs_update": bool(missing or outdated or unknown),
            "version": installed_version,
            "version_text": version_text(installed_version) if installed_version else None,
            "latest": latest,
            "latest_text": version_text(latest) if latest else None,
            "origin": candidate.get("origin") if candidate else None,
        }

    def _result(self, component, candidate, error, metadata):
        return {"component_id": component["id"], "candidate": candidate, "error": error,
                "status": self.status(component, candidate, metadata)}

    def local_results(self):
        """Status for every component without using the network (cache or built-in manifest)."""
        try:
            cleanup_stale_installs(self.out_dir)
        except OSError:
            pass
        metadata = self._load_state().get("components", {})
        cache = self._load_cache()
        results = {}
        for component in self._components:
            try:
                pinned = pinned_candidate(component) if component.get("release") else None
                cached = self._cached_candidate(component, cache)
                candidate = self._prefer(cached, pinned)
                results[component["id"]] = self._result(component, candidate, None, metadata)
            except Exception as error:  # one bad component must not break the launcher
                results[component["id"]] = {"component_id": component["id"], "candidate": None,
                                            "error": _network_error_text(error),
                                            "status": self.status(component, None, metadata)}
        return results

    def check(self, *, timeout=15, fetch_json_func=None, use_network=True, component_ids=None):
        """Check the requested components for the latest release (all when `component_ids` is
        omitted).  Network is used only for the requested loaded components; failures fall back to
        the cache/built-in manifest and are returned as each result's `error` (never raised), so a
        manual check can report them clearly."""
        if component_ids is None:
            selected = set(self._by_id)
        else:
            selected = set(component_ids)
            unknown = selected - set(self._by_id)
            if unknown:
                raise DllError(f"Unknown DLL component: {', '.join(sorted(unknown))}")
        fetcher = fetch_json_func or fetch_json
        metadata = self._load_state().get("components", {})
        cache = self._load_cache()
        changed = False
        results = {}
        for component in self._components:
            try:
                pinned = pinned_candidate(component) if component.get("release") else None
                cached = self._cached_candidate(component, cache)
                candidate = self._prefer(cached, pinned)
                error = None
                source = component["source"]
                if (use_network and component["id"] in selected
                        and component["mode"] == MODE_LOADED
                        and source["type"] in ("github_tag_files", "github_release_zip")):
                    try:
                        releases = fetcher(_api_url(source), timeout)
                        remote = select_remote_candidate(component, releases)
                        if remote is None:
                            error = ("No matching official release was found; using the built-in "
                                     "catalog.")
                        elif pinned and compare_versions(remote["version"], pinned["version"]) < 0:
                            candidate = pinned
                        else:
                            # GitHub publishes a digest for uploaded release assets but not for
                            # raw repository files.  For the version the manifest already pins,
                            # carry its published hashes into the remote candidate so the same
                            # SHA-256 verification applies.
                            if pinned and versions_equal(remote["version"], pinned["version"]):
                                if remote["kind"] == "files" and pinned["kind"] == "files":
                                    for name, spec in remote.get("files", {}).items():
                                        pinned_spec = pinned.get("files", {}).get(name) or {}
                                        if not spec.get("sha256") and pinned_spec.get("sha256"):
                                            spec["sha256"] = pinned_spec["sha256"]
                                        if spec.get("size") is None:
                                            spec["size"] = pinned_spec.get("size")
                                elif remote["kind"] == "zip" and pinned["kind"] == "zip":
                                    if not remote.get("sha256") and pinned.get("sha256"):
                                        remote["sha256"] = pinned["sha256"]
                                    if remote.get("size") is None:
                                        remote["size"] = pinned.get("size")
                            candidate = remote
                            cache[component["id"]] = _serialize_candidate(remote)
                            changed = True
                    except Exception as error_value:
                        error = (f"Could not check the official releases: "
                                 f"{_network_error_text(error_value)}")
                results[component["id"]] = self._result(component, candidate, error, metadata)
            except Exception as error:  # keep a usable result for the remaining components
                results[component["id"]] = {"component_id": component["id"], "candidate": None,
                                            "error": _network_error_text(error),
                                            "status": self.status(component, None, metadata)}
        if changed:
            try:
                self._save_cache(cache)
            except OSError:
                pass
        return results

    def _staging_dir(self, component_id):
        folder = self.root / "update" / "vendor-dlls"
        folder.mkdir(parents=True, exist_ok=True)
        staging = folder / f"{component_id}-{os.getpid()}-{secrets.token_hex(4)}"
        staging.mkdir(parents=True, exist_ok=False)
        return staging

    @staticmethod
    def _cleanup_staging(staging):
        shutil.rmtree(staging, ignore_errors=True)
        parent = staging.parent
        if parent.name == "vendor-dlls":
            for folder in (parent, parent.parent):
                if folder.name not in ("vendor-dlls", "update"):
                    break
                try:
                    folder.rmdir()
                except OSError:
                    break

    def _record_install(self, component_id, candidate, staged_files, records):
        try:
            state = self._load_state()
            state.setdefault("components", {})[component_id] = {
                "version": version_text(candidate["version"]),
                "tag": candidate.get("tag"),
                "origin": candidate.get("origin"),
                "installed_at": int(time.time()),
                "files": records,
            }
            self._save_state(state)
            return None
        except Exception as error:
            return f"The DLLs were installed, but their version record could not be saved: {error}"

    def _finish_install(self, component, candidate, staged_files, check_error=None, progress=None):
        records = {}
        for name in component["files"]:
            if name not in staged_files:
                raise DllError(f"The package is missing {name}: not installed.")
            spec = {}
            if candidate.get("kind") == "files":
                spec = (candidate.get("files") or {}).get(name) or {}
            if candidate.get("kind") == "zip":
                expected_sha = None
                expected_size = None
            else:
                expected_sha = spec.get("sha256")
                expected_size = spec.get("size")
            digest, actual = _verify_staged(staged_files[name], name, candidate,
                                            expected_sha, expected_size)
            release_versioned = (
                candidate.get("version_source") == "release"
                or component["source"].get("version_source") == "release")
            records[name] = {"sha256": digest, "size": staged_files[name].stat().st_size,
                             "version": version_text(candidate["version"])
                                        if release_versioned
                                        else (version_text(actual) if actual else version_text(candidate["version"]))}
        if progress:
            progress(0, 0)  # let the UI switch from "Downloading" to "Installing"
        atomic_install(self.out_dir, staged_files)
        warning = self._record_install(component["id"], candidate, staged_files, records)
        return {"component": component["id"], "version": version_text(candidate["version"]),
                "tag": candidate.get("tag"), "origin": candidate.get("origin"),
                "files": list(component["files"]), "check_error": check_error, "warning": warning}

    def install(self, component_id, candidate=None, *, progress=None, cancelled=None,
                timeout=60, allow_network=True, fetch_json_func=None):
        """Download, verify and atomically install a component.  Without a candidate, checks
        for the newest release first and falls back to the built-in catalog/cache if offline."""
        component = self.component(component_id)
        check_error = None
        if candidate is None:
            checked = self.check(timeout=timeout, fetch_json_func=fetch_json_func,
                                 use_network=allow_network, component_ids=[component_id])
            result = checked.get(component_id) or {}
            candidate = result.get("candidate")
            check_error = result.get("error")
            if candidate is None:
                raise DllError("No official download source is available for this component.")
        kind = candidate.get("kind")
        if kind == "manual":
            raise DllError("This component has no direct download: choose the official zip file "
                           "instead.")
        if kind not in ("files", "zip"):
            raise DllError(f"Unknown download kind for {component_id}: {kind!r}")
        staging = self._staging_dir(component_id)
        try:
            if kind == "files":
                specs = candidate.get("files") or {}
                known_sizes = [spec.get("size") for name, spec in specs.items() if name in component["files"]]
                total_known = sum(known_sizes) if len(known_sizes) == len(component["files"]) and all(
                    isinstance(size, int) and size > 0 for size in known_sizes) else 0
                staged = {}
                accumulated = 0
                for name in component["files"]:
                    if cancelled and cancelled():
                        raise DllError("Download cancelled.")
                    spec = specs.get(name)
                    if not isinstance(spec, dict) or not spec.get("url"):
                        raise DllError(f"The release has no download for {name}.")
                    expected_size = spec.get("size") or None
                    expected_sha = spec.get("sha256") or None
                    base = accumulated

                    def file_progress(done, _total, base=base):
                        if progress:
                            progress(base + done, total_known)

                    download_url(spec["url"], staging / name, progress=file_progress,
                                 cancelled=cancelled, timeout=timeout, expected_size=expected_size,
                                 expected_sha256=expected_sha)
                    accumulated += (staging / name).stat().st_size
                    staged[name] = staging / name
            else:
                archive = staging / "package.zip"
                download_url(candidate["url"], archive, progress=progress, cancelled=cancelled,
                             timeout=timeout, expected_size=candidate.get("size") or None,
                             expected_sha256=candidate.get("sha256"), attempts=3)
                staged = extract_zip_members(archive, candidate.get("members") or {},
                                             staging / "extract", cancelled=cancelled)
            if cancelled and cancelled():
                raise DllError("Install cancelled.")
            return self._finish_install(component, candidate, staged, check_error, progress)
        finally:
            self._cleanup_staging(staging)

    def install_zip(self, component_id, archive_path, *, progress=None, cancelled=None):
        """Install a component from a zip the player downloaded (manual_zip sources), verifying
        the official size/SHA-256 and members from the manifest."""
        component = self.component(component_id)
        candidate = pinned_candidate(component)
        if candidate is None or candidate.get("kind") != "manual":
            raise DllError(f"{component['title']} has no manual zip installation configured.")
        archive = Path(archive_path)
        if not archive.is_file():
            raise DllError(f"The chosen zip file does not exist: {archive}")
        if candidate.get("size") is not None and archive.stat().st_size != candidate["size"]:
            raise DllError(f"{archive.name} is {archive.stat().st_size} bytes, expected "
                           f"{candidate['size']} bytes for the official {version_text(candidate['version'])} "
                           "archive: not installed.")
        if candidate.get("sha256") and sha256_file(archive) != candidate["sha256"]:
            raise DllError(f"{archive.name} does not match the official SHA-256 of the "
                           f"{version_text(candidate['version'])} archive: not installed.")
        staging = self._staging_dir(component_id)
        try:
            staged = extract_zip_members(archive, candidate.get("members") or {},
                                         staging / "extract", cancelled=cancelled)
            return self._finish_install(component, candidate, staged, None, progress)
        finally:
            self._cleanup_staging(staging)

    def warnings(self, results, upscaler, frame_gen=False):
        """Missing/outdated DLL warnings for the upscaler/frame-generation role in use."""
        active_roles = roles_for_selection(upscaler, frame_gen)
        required = {}
        for role in sorted(active_roles):
            for component in self._components:
                if component["mode"] != MODE_LOADED:
                    continue
                role_files = (component.get("roles") or {}).get(role)
                if not role_files:
                    continue
                entry = required.setdefault(component["id"], {"roles": set(), "files": []})
                entry["roles"].add(role)
                for name in role_files:
                    if name not in entry["files"]:
                        entry["files"].append(name)
        warnings = []
        for component_id, need in required.items():
            component = self.component(component_id)
            result = results.get(component_id) or {}
            status = result.get("status") or {}
            files = status.get("files") or {}
            missing = [name for name in need["files"] if not (files.get(name) or {}).get("exists")]
            outdated = [name for name in need["files"]
                        if (files.get(name) or {}).get("exists")
                        and ((files.get(name) or {}).get("outdated")
                             or (files.get(name) or {}).get("unknown"))]
            if not missing and not outdated:
                continue
            candidate = result.get("candidate") or {}
            latest_text = status.get("latest_text") or (version_text(candidate.get("version"))
                                                        if candidate.get("version") else None)
            title = component["title"]
            if component_id == "nvidia_dlss" and need["roles"] == {"dlss"}:
                title = "NVIDIA DLSS"
            installed_versions = [
                f"{name} {((files.get(name) or {}).get('version_text') or 'version unknown')}"
                for name in need["files"] if (files.get(name) or {}).get("exists")
            ]
            if missing and outdated:
                issue = f"missing {', '.join(missing)} and out of date ({', '.join(outdated)})"
                short = f"{title} DLLs are missing or out of date."
            elif missing:
                issue = f"missing {', '.join(missing)}"
                short = f"{title} DLLs are missing."
            else:
                issue = f"out of date ({', '.join(outdated)})"
                short = f"{title} DLLs are out of date."
            if latest_text:
                short += f" Latest: {latest_text}."
            message = f"{title} DLLs are {issue}."
            if latest_text:
                message += f" Latest available: {latest_text}."
            if installed_versions:
                message += " Installed: " + "; ".join(installed_versions) + "."
            if result.get("error"):
                message += f" Online check: {result['error']}"
            has_any = any((files.get(name) or {}).get("exists") for name in need["files"])
            warnings.append({
                "component_id": component_id,
                "title": title,
                "roles": sorted(need["roles"]),
                "missing": missing,
                "outdated": outdated,
                "latest_text": latest_text,
                "short": short,
                "message": message,
                "button_text": "UPDATE" if (outdated or has_any) else "DOWNLOAD",
            })
        return warnings


def installed_release_version(root, component_id, name):
    """Module-level helper for UI code reading a release-versioned installed runtime."""
    try:
        return DllManager(root).installed_release_version(component_id, name)
    except (DllError, OSError):
        return None
