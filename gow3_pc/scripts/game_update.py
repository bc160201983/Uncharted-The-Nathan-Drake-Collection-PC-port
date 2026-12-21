"""Read-only combined view of a dumped base game and its separate update folder.

The update (eboot.bin, sce_sys, ...) is laid over the base game in a temporary folder, so
neither dump is modified. Whatever the update does not touch is linked as a whole (a symlink,
or a junction / hard link on Windows without the symlink privilege, see mods.make_link), so
a 47 GB game costs a handful of links. Names are matched without regard to case.
"""
import os
from pathlib import Path
import shutil
import tempfile
import time

from mods import LINKED, is_link, make_link


def overlay(source, dest):
    """Lays source over dest: its files replace dest's, folders are merged, names are
    case-insensitive. dest holds links to the base; a folder both have is made a real one."""
    entries = {entry.name.casefold(): entry for entry in dest.iterdir()}
    for item in source.iterdir():
        match = entries.get(item.name.casefold(), dest / item.name)
        if item.is_dir() and match.exists() and match.is_dir():
            if is_link(match):  # a linked folder of the base: replace the link by a merged copy
                inner = match.resolve(strict=True)
                remove(match)
                match.mkdir()
                for child in inner.iterdir():
                    make_link(match / child.name, child)
            overlay(item, match)
        else:
            if match.exists() or is_link(match):
                remove(match)
            make_link(match, item)


def remove(path):
    """Removes a file, link or folder of a view without following links into the dumps."""
    path = Path(path)
    if is_link(path):
        if os.name == 'nt' and path.is_dir():  # a junction or a directory symlink
            os.rmdir(path)
        else:
            path.unlink()
        LINKED.pop(str(path), None)  # the name may become a real (merged) folder
    elif path.is_dir():
        for child in list(path.iterdir()):
            remove(child)
        path.rmdir()
    else:
        path.unlink()


def create_view(base, update, out):
    """The folder holding base with update over it, made in out; the caller removes it."""
    from patches import game_title_id
    base, update = Path(base).resolve(), Path(update).resolve()
    base_id, update_id = game_title_id(base), game_title_id(update)
    if not update_id:
        # An extracted update may keep no sce_sys/param.sfo (24 Nov 2026: the port then refused a
        # real 1.02 and every fix written for 1.02 was skipped). Its files are laid over the base,
        # so the base's title id is the only one there is.
        update_id = base_id
    if not base_id or base_id != update_id:
        raise ValueError(f'Game and update are not the same title: {base_id} / {update_id}')
    if base == update or base in update.parents or update in base.parents:
        raise ValueError('Choose two separate folders for the game and its update')
    if not (update / 'eboot.bin').is_file():
        raise ValueError('The update folder needs eboot.bin and sce_sys/')
    Path(out).mkdir(parents=True, exist_ok=True)
    target = Path(tempfile.mkdtemp(prefix='game-update-', dir=out))
    try:
        # Which process owns it: STOP kills the wrapper without running its finally (24 Nov 2026,
        # #387), so remove_stale_views uses this to tell an abandoned view from a live one.
        (target / '.probe-pid').write_text(str(os.getpid()), encoding='ascii')
        # Folders first: a drive without links (exFAT, FAT32) fails at the first one, before
        # any file is copied.
        for entry in sorted(base.iterdir(), key=lambda entry: not entry.is_dir()):
            make_link(target / entry.name, entry)
        overlay(update, target)
    except BaseException:
        remove_view(target)
        raise
    return target


def _pid_alive(pid):
    """Whether process `pid` is still running."""
    try:
        pid = int(pid)
    except (TypeError, ValueError):
        return False
    if pid <= 0:
        return False
    if os.name != 'nt':
        try:
            os.kill(pid, 0)
        except OSError:
            return False
        return True
    import ctypes
    kernel32 = ctypes.windll.kernel32
    handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return False
    try:
        code = ctypes.c_ulong()
        if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
            return False
        return code.value == 259  # STILL_ACTIVE
    finally:
        kernel32.CloseHandle(handle)


def remove_stale_views(out, legacy_age_s=86400):
    """Removes the views whose process is gone: STOP and crashes leave them behind (#387). A view
    with no owner marker is only removed when it is older than `legacy_age_s`, so a run of an older
    version is never deleted while it is starting."""
    out = Path(out)
    if not out.is_dir():
        return 0
    removed = 0
    now = time.time()
    for entry in out.iterdir():
        if not entry.is_dir() or not entry.name.startswith('game-update-'):
            continue
        marker = entry / '.probe-pid'
        try:
            if marker.is_file():
                if _pid_alive(marker.read_text(encoding='ascii', errors='replace').strip()):
                    continue
            elif now - entry.stat().st_mtime < legacy_age_s:
                continue
        except OSError:
            continue
        try:
            remove(entry)
            removed += 1
        except OSError:  # a file of the game is still open: next time
            continue
    return removed


def remove_view(path):
    """Deletes a view made by create_view (the dumps stay untouched)."""
    if Path(path).exists():
        remove(path)
