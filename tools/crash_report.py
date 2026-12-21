"""Local crash-report helpers for tools/probe_uncharted.py and the launcher (the crash-time
companion of tools/hang_report.py).

The runtime (gow3_pc/src/runtime_crash.c) writes crash-<utc>-<pid>[-n].txt and, on Windows, a
matching .dmp into GOW3_CRASH_DIR before the process ends. Nothing here uploads anything: these
helpers only find the files a run produced, bound the folder's size and append their paths to the
run log so the launcher can surface them in its crash message."""
from pathlib import Path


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
