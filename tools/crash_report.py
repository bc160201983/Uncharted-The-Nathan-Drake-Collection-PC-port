"""Local crash-report helpers for tools/probe_uncharted.py and the launcher (the crash-time
companion of tools/hang_report.py).

The runtime (gow3_pc/src/runtime_crash.c) writes crash-<utc>-<pid>[-n].txt and, on Windows, a
matching .dmp into GOW3_CRASH_DIR before the process ends. The file helpers below upload nothing:
they find the files a run produced, bound the folder's size and append their paths to the run log
so the launcher can surface them in its crash message.

For GitHub bug reports, build_report() turns the crash, hardware data and the complete text of
the crash report and boot.log into a ready-to-paste issue body. Both files are placed in
collapsible <details> blocks, so the issue stays readable without asking the player to upload
attachments. With upload_logs=True (or an explicit uploader callable), the complete report text
is also uploaded as one permanent, client-side encrypted PrivateBin paste through
tools/crash_upload.py; the returned link then appears prominently in the clipboard/bundle body
and in the compact prefilled GitHub issue, so the issue never needs to carry the multi-MB logs.
If the upload is unavailable or fails, the previous offline behavior is kept unchanged. issue_url()
builds GitHub's new-issue form link: it uses the complete body when the encoded URL fits GitHub's
length limit, otherwise it uses a compact body with the newest lines in the same collapsible
sections while the launcher keeps the complete report on the clipboard and in a saved local
bundle."""
from pathlib import Path
import html
import os
import platform
import re
import time
from urllib.parse import urlencode


REPO = "bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port"
NEW_ISSUE_URL = f"https://github.com/{REPO}/issues/new"
ISSUE_TEMPLATE_URL = f"https://github.com/{REPO}/blob/main/.github/ISSUE_TEMPLATE/crash-report.md"
MAX_URL_LENGTH = 6000
MAX_LOG_CHARS = 3500
MAX_REPORT_CHARS = 5000


KEEP_REPORTS = 10
KEEP_DUMPS = 5


def _is_report(path):
    return path.is_file() and path.name.startswith("crash-") and path.suffix == ".txt"


def _is_dump(path):
    return path.is_file() and path.name.startswith("crash-") and path.suffix == ".dmp"


def artifacts(directory, before=()):
    """(reports, dumps) created in `directory` whose names are not in `before` (names from a
    snapshot taken before the game started). Sorted by name; an empty folder or a missing one
    gives two empty lists."""
    directory = Path(directory)
    reports, dumps = [], []
    if not directory.is_dir():
        return reports, dumps
    seen = set(before)
    try:
        entries = sorted(directory.iterdir(), key=lambda path: path.name)
    except OSError:
        return reports, dumps
    for path in entries:
        if path.name in seen:
            continue
        if _is_report(path):
            reports.append(path)
        elif _is_dump(path):
            dumps.append(path)
    return reports, dumps


def prune(directory, keep_reports=KEEP_REPORTS, keep_dumps=KEEP_DUMPS):
    """Keep the newest `keep_reports` text reports and `keep_dumps` minidumps in the folder.
    Returns the removed paths. Best effort: files that cannot be removed stay."""
    directory = Path(directory)
    removed = []
    if not directory.is_dir():
        return removed
    for pattern, check, keep in (("crash-*.txt", _is_report, max(0, keep_reports)),
                                 ("crash-*.dmp", _is_dump, max(0, keep_dumps))):
        files = []
        for path in directory.glob(pattern):
            try:
                if check(path):
                    files.append(path)
            except OSError:
                pass
        def order(path):
            try:
                return (path.stat().st_mtime_ns, path.name)
            except OSError:
                return (0, path.name)

        files.sort(key=order, reverse=True)
        for old in files[keep:]:
            try:
                old.unlink()
                removed.append(old)
            except OSError:
                pass
    return removed


def log_lines(reports, dumps):
    """Log lines the launcher understands (alongside the runtime's own 'Crash report:' lines)."""
    return ([f"Crash reporter: report {path}" for path in reports] +
            [f"Crash reporter: dump {path}" for path in dumps])


def append_log(log_path, reports, dumps):
    """Append the crash artifact paths to the run log (after the process ended)."""
    lines = log_lines(reports, dumps)
    if not lines:
        return
    with open(log_path, "ab") as log:
        log.write(("\n" + "\n".join(lines) + "\n").encode("utf-8"))


# ---- Automated GitHub crash report ---------------------------------------------------------

def _windows_hardware():
    """CPU, GPU and RAM names without spawning a process (the crash dialog must stay responsive)."""
    result = {}
    try:
        import winreg
    except ImportError:
        return result
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
            result["CPU"] = str(winreg.QueryValueEx(key, "ProcessorNameString")[0]).strip()
    except OSError:
        pass
    try:
        gpus = []
        base = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, base) as root:
            index = 0
            while True:
                try:
                    name = winreg.EnumKey(root, index)
                except OSError:
                    break
                index += 1
                if not name.isdigit():
                    continue
                try:
                    with winreg.OpenKey(root, name) as key:
                        value = str(winreg.QueryValueEx(key, "DriverDesc")[0]).strip()
                except OSError:
                    continue
                if value and value not in gpus:
                    gpus.append(value)
        if gpus:
            result["GPU"] = " / ".join(gpus)
    except OSError:
        pass
    try:
        import ctypes

        class MemoryStatusEx(ctypes.Structure):
            _fields_ = [
                ("dwLength", ctypes.c_ulong),
                ("dwMemoryLoad", ctypes.c_ulong),
                ("ullTotalPhys", ctypes.c_ulonglong),
                ("ullAvailPhys", ctypes.c_ulonglong),
                ("ullTotalPageFile", ctypes.c_ulonglong),
                ("ullAvailPageFile", ctypes.c_ulonglong),
                ("ullTotalVirtual", ctypes.c_ulonglong),
                ("ullAvailVirtual", ctypes.c_ulonglong),
                ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
            ]

        status = MemoryStatusEx()
        status.dwLength = ctypes.sizeof(status)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
            gib = status.ullTotalPhys / (1024 ** 3)
            result["RAM"] = f"{gib:.1f} GiB"
    except (AttributeError, OSError, ValueError):
        pass
    return result


def hardware_info():
    """A short hardware/OS summary for the crash template. Never raises."""
    info = {
        "OS": f"{platform.system()} {platform.release()} ({platform.version()})".strip(),
        "CPU": platform.processor() or platform.machine() or "unknown",
        "GPU": "unknown",
        "RAM": "unknown",
    }
    if os.name == "nt":
        info.update({key: value for key, value in _windows_hardware().items() if value})
    return info


def _read_excerpt(path, max_chars, max_lines=100):
    try:
        text = Path(path).read_bytes().decode("utf-8", errors="replace")
    except OSError:
        return ""
    lines = text.splitlines()
    if len(lines) > max_lines:
        text = "\n".join(lines[-max_lines:])
        text = "… (earlier lines omitted)\n" + text
    if len(text) > max_chars:
        text = "… (start omitted)\n" + text[-max_chars:]
    return text.rstrip()


def _read_full(path):
    """The complete UTF-8 text of a crash artifact (invalid bytes replaced, newlines normalised)."""
    try:
        text = Path(path).read_bytes().decode("utf-8", errors="replace")
    except OSError:
        return ""
    return text.replace("\r\n", "\n").replace("\r", "\n").rstrip()


def _spoiler(summary, text):
    """A collapsible GitHub Markdown section; the log stays a literal code block in its body."""
    return ["<details>", f"<summary>{html.escape(summary, quote=False)}</summary>", ""] + \
        _code_block(text) + ["", "</details>"]


def _short_title(reason, game, version):
    who = (game or "Uncharted").strip()
    ver = f"port {version}" if version else "port version unknown"
    return f"[Crash] {who} ({ver})"


def _table_value(value):
    return str(value).replace("|", "\\|").replace("\r", " ").replace("\n", " ")


def _code_block(text):
    """A fenced code block whose fence is longer than any backtick run in the text, so log lines
    containing ``` cannot end the block and turn into Markdown headings."""
    text = str(text).rstrip()
    longest = max((len(run) for run in re.findall(r"`+", text)), default=0)
    fence = "`" * max(3, longest + 1)
    return [fence + "text", text, fence]


def _compose_body(reason, hardware, files, version, game, game_version, region, settings,
                  report_text, log_text, dump_name="", compact=False, report_name="", log_name="",
                  log_url=""):
    lines = [
        "## What were you doing when it crashed?",
        "<!-- Please describe what you were doing, and whether it happens every time. -->",
        "",
        "## Crash details",
    ]
    lines += _code_block((reason or "The game stopped unexpectedly.").strip())
    lines += [
        "",
        "## Hardware and software",
        "| | |",
        "| --- | --- |",
        f"| Port version | {_table_value(version or 'unknown')} |",
    ]
    if game:
        lines.append(f"| Game | {_table_value(game)} |")
    if game_version or region:
        detail = " / ".join(part for part in (game_version, region) if part)
        lines.append(f"| Game version | {_table_value(detail)} |")
    for key in ("OS", "CPU", "GPU", "RAM"):
        lines.append(f"| {key} | {_table_value(hardware.get(key, 'unknown'))} |")
    if settings:
        lines += ["", "### Settings"] + _code_block(settings.strip())
    lines += ["", "## Logs"]
    if log_url:
        lines += ["",
                  "Complete crash report and boot.log (client-side encrypted, stored "
                  f"permanently): {log_url}", ""]
    if compact:
        if log_url:
            lines += ["_Short latest-lines excerpts; the complete crash report and boot.log "
                      "are in the encrypted link above._", ""]
        else:
            lines += ["_This link has shortened excerpts because GitHub limits prefilled issue "
                      "links._", ""]
    if report_text:
        report_label = (report_name or "crash report") + (" — full text" if not compact
                                                           else " — latest lines")
        lines += _spoiler(report_label, report_text) + [""]
    if log_text:
        log_label = (log_name or "boot.log") + (" — full text" if not compact
                                                else " — latest lines")
        lines += _spoiler(log_label, log_text) + [""]
    if not report_text and not log_text:
        if log_url:
            lines += ["The complete crash report and boot.log are in the encrypted link above."]
        else:
            lines += ["No crash report or boot.log text was available."]
    if dump_name:
        lines += ["", f"The binary crash dump `{dump_name}` stays in the local crash folder; "
                      "it is not pasted into the issue."]
    lines += ["", "Crash report template: " + ISSUE_TEMPLATE_URL]
    return "\n".join(lines).rstrip() + "\n"


def _url_fits(title, body, max_length=MAX_URL_LENGTH):
    # Encoding only makes the body longer, so skip the multi-megabyte log encoding when the raw
    # lengths already rule out a prefilled link (the usual case for full boot logs).
    if len(NEW_ISSUE_URL) + len(title) + len(body) + 32 > max_length:
        return False
    return len(NEW_ISSUE_URL + "?" + urlencode({"title": title, "body": body})) <= max_length


class _UploadDisabled(Exception):
    """The user turned crash-log uploads off (GOW3_CRASH_UPLOAD); no error is reported."""


def _upload_disabled_by_env():
    return os.environ.get("GOW3_CRASH_UPLOAD", "").strip().lower() in (
        "0", "false", "no", "off")


_crash_upload_module = None


def _load_crash_upload():
    """Import tools/crash_upload.py: the launcher loads this file by path with tools/ not on
    sys.path, so fall back to loading the sibling file and cache it for later reports."""
    global _crash_upload_module
    if _crash_upload_module is not None:
        return _crash_upload_module
    try:
        import crash_upload
        _crash_upload_module = crash_upload
        return crash_upload
    except Exception:
        import importlib.util
        path = Path(__file__).with_name("crash_upload.py")
        try:
            spec = importlib.util.spec_from_file_location("crash_upload", path)
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
        except Exception as exc:
            raise RuntimeError("the bundled crash_upload module is missing") from exc
        _crash_upload_module = module
        return module


def _upload_line(title, body):
    return f"# {title}\n\n{body}"


def _upload_error_text(exc, upload_text):
    """A short, human-readable upload failure without the report text."""
    detail = str(exc)
    if detail and upload_text in detail:
        detail = detail.replace(upload_text, "[crash report text]")
    detail = " ".join(detail.split())
    if len(detail) > 300:
        detail = detail[:297] + "..."
    message = detail or type(exc).__name__
    if isinstance(exc, Exception) and not detail:
        message = type(exc).__name__
    return message


def _uploaded_url_body(title, reason, hardware, files, version, game, game_version, region,
                       report_path, boot_log, dump_name, report_name, log_name, log_url):
    """The compact prefilled issue body when the logs live in the encrypted paste: crash summary,
    hardware table, the paste link and (when the GitHub URL limit leaves room) short latest-line
    excerpts. Always fits GitHub's prefilled-link limit, so inline_prefilled stays True."""
    budgets = ((700, 900), (350, 450), (0, 0))
    candidate = ""
    for report_budget, log_budget in budgets:
        url_report = (_read_excerpt(report_path, report_budget) if report_path and report_budget
                      else "")
        url_log = (_read_excerpt(boot_log, log_budget, max_lines=30)
                   if boot_log and log_budget else "")
        candidate = _compose_body(
            reason, hardware, files, version, game, game_version, region, "", url_report, url_log,
            dump_name=dump_name, compact=True, report_name=report_name, log_name=log_name,
            log_url=log_url)
        if _url_fits(title, candidate):
            return candidate
    # Extreme fallback: shorten even the crash summary so the link always fits.
    short_reason = _shorten_markdown(
        (reason or "The game stopped unexpectedly.").strip(), 400)
    candidate = _compose_body(
        short_reason, hardware, files, version, game, game_version, region, "", "", "",
        dump_name=dump_name, compact=True, report_name=report_name, log_name=log_name,
        log_url=log_url)
    return candidate


def build_report(reason, *, boot_log=None, report_path=None, dump_path=None, hardware=None,
                 version="", game="", game_version="", region="", settings="", created=None,
                 upload_logs=False, uploader=None):
    """Build a GitHub-ready crash report.

    Returns {"title", "body", "url_body", "inline_prefilled", "files", "hardware", "created",
    "bundle_name", "log_url", "upload_error"}. `body` is the full report for the clipboard/bundle,
    with the complete text of the crash report and boot.log in collapsible sections. `url_body`
    is the same body when GitHub's prefilled link can carry it; otherwise it is a compact body
    with collapsible excerpts, so the link stays usable. `inline_prefilled` says which one was
    used. `files` lists only files that exist on disk.

    Uploading is opt-in: when `upload_logs` is True (or an `uploader` callable is given), the
    complete title+body text is uploaded as one permanent client-side encrypted PrivateBin paste
    (via tools/crash_upload.py unless `uploader(text)` is supplied). On success `log_url` holds
    the link, `body` and `url_body` show it prominently, and the prefilled `url_body` stays
    compact (crash summary, hardware table, link and short excerpts) so GitHub's URL limit is not
    hit; `inline_prefilled` is True. On failure `upload_error` explains why and the report falls
    back to the previous offline behavior. No network or upload attempt happens by default."""
    created = created or time.strftime("%Y-%m-%d %H:%M:%S")
    hardware = dict(hardware or hardware_info())
    files = []
    for path in (boot_log, report_path, dump_path):
        if path and Path(path).is_file():
            files.append(str(Path(path)))
    report_text = _read_full(report_path) if report_path else ""
    log_text = _read_full(boot_log) if boot_log else ""
    title = _short_title(reason, game, version)
    report_name = Path(report_path).name if report_path else ""
    log_name = Path(boot_log).name if boot_log else ""
    dump_name = Path(dump_path).name if dump_path and Path(dump_path).is_file() else ""
    body = _compose_body(reason, hardware, files, version, game, game_version, region, settings,
                         report_text, log_text, dump_name=dump_name,
                         report_name=report_name, log_name=log_name)
    log_url = ""
    upload_error = ""
    upload_attempted = upload_logs or uploader is not None
    if upload_attempted and uploader is None and _upload_disabled_by_env():
        upload_attempted = False
    if upload_attempted:
        upload_text = _upload_line(title, body)
        try:
            if uploader is not None:
                result = uploader(upload_text)
            else:
                result = _load_crash_upload().upload_text(upload_text)
            if isinstance(result, dict):
                log_url = str(result.get("url") or "").strip()
            else:
                log_url = str(result or "").strip()
            if not log_url:
                raise ValueError("upload returned no link")
        except Exception as exc:
            log_url = ""
            upload_error = _upload_error_text(exc, upload_text)
    if log_url:
        body = _compose_body(reason, hardware, files, version, game, game_version, region,
                             settings, report_text, log_text, dump_name=dump_name,
                             report_name=report_name, log_name=log_name, log_url=log_url)
        url_body = _uploaded_url_body(
            title, reason, hardware, files, version, game, game_version, region,
            report_path, boot_log, dump_name, report_name, log_name, log_url)
        inline_prefilled = _url_fits(title, url_body)
        if not inline_prefilled:
            # Never drop the link: an extreme case (e.g. a huge paste URL) gets a minimal body
            # that puts the link first, so GitHub's link shortening cannot remove it.
            url_body = ("## Logs\n\n"
                        "Complete crash report and boot.log (client-side encrypted, stored "
                        f"permanently): {log_url}\n")
            inline_prefilled = _url_fits(title, url_body)
    else:
        inline_prefilled = _url_fits(title, body)
        if inline_prefilled:
            url_body = body
        else:
            url_report = _read_excerpt(report_path, 1000) if report_path else ""
            url_log = _read_excerpt(boot_log, 1200, max_lines=30) if boot_log else ""
            url_body = _compose_body(reason, hardware, files, version, game, game_version, region,
                                     "", url_report, url_log, dump_name=dump_name, compact=True,
                                     report_name=report_name, log_name=log_name)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    return {
        "title": title,
        "body": body,
        "url_body": url_body,
        "inline_prefilled": inline_prefilled,
        "files": files,
        "hardware": hardware,
        "created": created,
        "bundle_name": f"crash-report-{stamp}.md",
        "log_url": log_url,
        "upload_error": upload_error,
    }


def write_bundle(report, folder):
    """Save the full report text beside the crash files and return its path. Raises OSError when
    the folder or file cannot be written."""
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / report.get("bundle_name", "crash-report.md")
    if path.exists():
        stem, suffix = path.stem, path.suffix
        number = 2
        while path.exists():
            path = folder / f"{stem}-{number}{suffix}"
            number += 1
    text = f"# {report.get('title', 'Crash report')}\n\n{report.get('body', '')}"
    path.write_text(text, encoding="utf-8", newline="\n")
    return path


def _shorten_markdown(body, limit):
    """A prefix of `body` at a line boundary, with an open code fence closed."""
    if limit <= 0:
        return ""
    cut = body.rfind("\n", 0, limit)
    if cut < 0:
        cut = limit
    prefix = body[:cut].rstrip()
    fences = sum(1 for line in prefix.splitlines() if re.match(r"^\s*`{3,}", line))
    if fences % 2:
        prefix += "\n```"
    return prefix


def issue_url(title, body, max_length=MAX_URL_LENGTH):
    """GitHub new-issue URL with the title and body prefilled. If even the compact body is too
    long for a reliable URL, shorten at a line boundary and close any open code fence."""
    def make(candidate):
        return NEW_ISSUE_URL + "?" + urlencode({"title": title, "body": candidate})

    url = make(body)
    if len(url) <= max_length:
        return url
    note = "\n\n… (the rest of this report was shortened to fit this GitHub link.)\n"
    low, high = 0, len(body)
    best = make(note)
    while low <= high:
        middle = (low + high) // 2
        candidate = make(_shorten_markdown(body, middle) + note)
        if len(candidate) <= max_length:
            best = candidate
            low = middle + 1
        else:
            high = middle - 1
    return best
