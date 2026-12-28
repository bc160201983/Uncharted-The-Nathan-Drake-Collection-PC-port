"""Upload a crash report as a permanent, client-side encrypted PrivateBin paste.

Uses the maintained `privatebin` PyPI library (https://pypi.org/project/privatebin/,
MIT licensed; https://github.com/Ravencentric/privatebin) rather than implementing the
PrivateBin protocol or its encryption here. The library encrypts the report in this process
with AES-GCM and puts the key in the URL fragment (zero-knowledge: the server only stores
ciphertext). Pastes are always created with Expiration.NEVER so crash logs stay available
permanently for maintainers.

The library is imported lazily: the launcher and the local crash report still work when it is
missing (the package should always ship it via tools/copy_python.py). Report contents, the
decryption key and the delete token are never written to error messages or logs.

Server order defaults to https://privatebin.mupim.ar/, https://0.0g.gg/ and
https://p.kapsi.fi/ (all verified to support permanent pastes); set GOW3_CRASH_PASTE_URL to a
comma-separated list of base URLs to override it.
"""
import os
import threading


ENV_VAR = "GOW3_CRASH_PASTE_URL"
DEFAULT_SERVERS = (
    "https://privatebin.mupim.ar/",
    "https://0.0g.gg/",
    "https://p.kapsi.fi/",
)
DEFAULT_TIMEOUT = 10.0
DEFAULT_TOTAL_TIMEOUT = 20.0
UNAVAILABLE_MESSAGE = (
    "Crash log upload is unavailable because the privatebin Python package is not installed. "
    "Reinstall or update the launcher package so it includes the bundled privatebin library "
    "(for development: pip install privatebin).")
NEVER_EXPIRATION = "never"
PLAIN_TEXT_FORMATTER = "plaintext"


class UploadError(Exception):
    """A human-readable upload failure. Never contains the report text or upload secrets."""


def upload_enabled():
    """False when the user opted out with GOW3_CRASH_UPLOAD=0/false/no/off."""
    return os.environ.get("GOW3_CRASH_UPLOAD", "").strip().lower() not in (
        "0", "false", "no", "off")


def library_available():
    """True when the privatebin library and its HTTP client can be imported."""
    try:
        import httpx  # noqa: F401
        import privatebin  # noqa: F401
    except Exception:
        return False
    return True


def _load_privatebin():
    try:
        import httpx
        import privatebin
    except Exception as exc:
        raise UploadError(UNAVAILABLE_MESSAGE) from exc
    return privatebin, httpx


def _normalize_server(server):
    server = str(server).strip()
    if server and not server.endswith("/"):
        server += "/"
    return server


def configured_servers():
    """The servers to try, in order: GOW3_CRASH_PASTE_URL when set, else DEFAULT_SERVERS."""
    raw = os.environ.get(ENV_VAR, "")
    if raw.strip():
        servers = tuple(_normalize_server(part) for part in raw.split(",") if part.strip())
        if servers:
            return servers
    return tuple(DEFAULT_SERVERS)


def _safe_reason(exc, text):
    """A short, single-line failure reason with the report text removed."""
    detail = str(exc)
    if text and detail and text in detail:
        detail = detail.replace(text, "[crash report text]")
    detail = " ".join(detail.split())
    if len(detail) > 240:
        detail = detail[:237] + "..."
    name = type(exc).__name__
    return f"{name}: {detail}" if detail else name


def _default_create(text, *, server, timeout, client_factory=None,
                    expiration=NEVER_EXPIRATION, formatter=PLAIN_TEXT_FORMATTER):
    """Create one paste with the real privatebin library on `server`.

    A bounded-time HTTP client is passed to PrivateBin so a slow or dead server cannot hang the
    crash dialog. The receipt is returned to upload_text(), which extracts only its public link.
    """
    privatebin, httpx = _load_privatebin()
    client = (client_factory(timeout) if client_factory is not None
              else httpx.Client(timeout=timeout))
    try:
        paste = privatebin.PrivateBin(server, client=client).create(
            text,
            expiration=privatebin.Expiration.NEVER,
            formatter=privatebin.Formatter.PLAIN_TEXT)
        return paste
    finally:
        close = getattr(client, "close", None)
        if callable(close):
            close()


def _receipt_url(receipt):
    """The full link (including the key fragment) from a PrivateBin receipt-like result."""
    url = getattr(receipt, "url", None)
    if url is None and isinstance(receipt, dict):
        url = receipt.get("url")
    if url is None:
        raise ValueError("upload returned no link")
    if hasattr(url, "unmask"):
        url = url.unmask()
    url = str(url).strip()
    if not url:
        raise ValueError("upload returned an empty link")
    return url


def _upload_servers(text, *, servers, timeout, create_func, client_factory):
    failures = []
    for server in servers:
        try:
            receipt = create_func(
                text, server=server, timeout=timeout, client_factory=client_factory,
                expiration=NEVER_EXPIRATION, formatter=PLAIN_TEXT_FORMATTER)
            url = _receipt_url(receipt)
            return {"url": url, "server": server}
        except Exception as exc:
            failures.append(f"{server} ({_safe_reason(exc, text)})")
    count = len(failures)
    noun = "server" if count == 1 else "servers"
    raise UploadError(
        f"Could not upload the crash report: all {count} PrivateBin {noun} failed. "
        + "; ".join(failures)
        + ". Check your internet connection or try again later.")


def upload_text(text, *, servers=None, timeout=DEFAULT_TIMEOUT, create_func=None,
                client_factory=None, total_timeout=DEFAULT_TOTAL_TIMEOUT):
    """Upload `text` as a permanent encrypted plain-text PrivateBin paste.

    Tries `servers` (or configured_servers() when None) in order and returns
    {"url": full_link_with_key, "server": server_that_accepted_it}. Raises UploadError with a
    human-readable message when uploads are disabled, the library is unavailable, the total
    time budget runs out or every server fails. The whole attempt is bounded by `total_timeout`
    seconds so a slow or unreachable server cannot hang the crash dialog indefinitely. Neither
    the report text, the decryption key nor the delete token is included in raised errors.

    `create_func` and `client_factory` are injection points for tests: create_func follows the
    `_default_create` keyword signature (returning a receipt-like object or a dict with "url"),
    and client_factory(timeout) returns an httpx-like client used by the real library path.
    """
    if not upload_enabled():
        raise UploadError("Crash log upload is disabled (GOW3_CRASH_UPLOAD=0).")
    if create_func is None:
        _load_privatebin()
        create_func = _default_create
    if servers is None:
        servers = configured_servers()
    servers = tuple(_normalize_server(server) for server in servers if str(server).strip())
    if not servers:
        raise UploadError("Could not upload the crash report: no PrivateBin servers are "
                          "configured. Check GOW3_CRASH_PASTE_URL.")
    outcome = {}

    def worker():
        try:
            outcome["result"] = _upload_servers(
                text, servers=servers, timeout=timeout, create_func=create_func,
                client_factory=client_factory)
        except BaseException as exc:  # delivered to the caller below
            outcome["error"] = exc

    thread = threading.Thread(target=worker, name="crash-upload", daemon=True)
    thread.start()
    thread.join(total_timeout)
    if thread.is_alive():
        raise UploadError(
            f"Could not upload the crash report: timed out after {total_timeout:.0f} s. "
            "Check your internet connection or try again later.")
    if "error" in outcome:
        raise outcome["error"]
    return outcome["result"]
