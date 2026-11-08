"""Atomic replacement of launcher settings text files.

Adapted for gow3_pc from poncho-ajmv's launcher atomic writes in Supermedo/uncharted_pc #605:
the complete new contents go to a sibling temporary file, which is then renamed over the old
file. A failed write or replace leaves the previous configuration intact and removes the
temporary file. A short retry covers a reader briefly holding the destination without delete
sharing (the game and the launcher both read their settings file).
"""
import os
from pathlib import Path
import tempfile
import time


def atomic_write_text(path, text, *, retries=4, retry_delay=0.02):
    """Write `text` to `path` atomically; raises OSError (previous file preserved) on failure."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=path.parent,
                                         prefix=f".{path.name}.", suffix=".tmp",
                                         delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(text)
        for attempt in range(retries + 1):
            try:
                os.replace(temporary, path)
                temporary = None
                return path
            except PermissionError:
                if attempt == retries:
                    raise
                time.sleep(retry_delay * (attempt + 1))
    finally:
        if temporary is not None:
            try:
                temporary.unlink()
            except FileNotFoundError:
                pass
    return path
