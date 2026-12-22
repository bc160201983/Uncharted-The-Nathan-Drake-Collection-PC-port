"""Copy speech packs from another Uncharted Collection dump into this game folder (#437).

The games load their dialogue from *_ps4.psarc files under the paths below, and all regional
copies recognise the same pack names. This helper copies only those packs (never game
executables or other assets), refuses to overwrite existing packs unless asked, and writes each
file atomically so an interrupted copy cannot leave a half pack in the game folder."""
from pathlib import Path
import os
import shutil


# game folder relative paths used by the three games' file systems.
SPEECH_PATTERNS = (
    "u1data/build/main/sound1/speech/*_ps4.psarc",
    "u2data/build/main/sound1/speech/*_ps4.psarc",
    "u3data/build/main/sound1/streams/speech/*_ps4.psarc",
)


def _source_roots(source):
    source = Path(source)
    roots = [source, source / "game", source / "uroot", source / "game" / "uroot"]
    try:
        children = sorted(entry for entry in source.iterdir() if entry.is_dir())
    except OSError:
        children = []
    for entry in children:
        roots += [entry, entry / "game", entry / "uroot", entry / "game" / "uroot"]
    seen = set()
    result = []
    for root in roots:
        try:
            key = root.resolve()
        except OSError:
            key = root
        if key not in seen and root.is_dir():
            seen.add(key)
            result.append(root)
    return result


def find_speech_packs(source, language=None):
    """{relative destination path: source file} for the speech PSARC packs found under source."""
    found = {}
    prefix = f"{language.lower()}_" if language else ""
    for root in _source_roots(source):
        for pattern in SPEECH_PATTERNS:
            for pack in sorted(root.glob(pattern)):
                if not pack.is_file() or (prefix and not pack.name.lower().startswith(prefix)):
                    continue
                relative = pack.relative_to(root)
                found.setdefault(relative, pack)
    return found


def import_packs(source, target, *, language=None, replace=False, dry_run=False):
    """Copy missing speech packs from source into target (a game folder).

    Returns {"available": {relative string: source path}, "copied": [relative strings],
    "skipped": [relative strings], "to_copy": [relative strings for dry_run]}. Existing files are skipped
    unless replace=True; a failed copy leaves the previous destination untouched."""
    target = Path(target)
    if not (target / "eboot.bin").is_file() or not (target / "sce_sys" / "param.sfo").is_file():
        raise ValueError(f"{target} is not an extracted Uncharted game folder (eboot.bin and sce_sys/param.sfo)")
    available = find_speech_packs(source, language)
    if not available:
        wanted = f"{language} " if language else ""
        raise ValueError(f"No {wanted}speech packs (*_ps4.psarc) were found in {source}")
    copied, skipped, to_copy = [], [], []
    for relative, pack in available.items():
        destination = target / relative
        if destination.exists() and not replace:
            skipped.append(str(relative).replace("\\", "/"))
            continue
        if dry_run:
            to_copy.append(str(relative).replace("\\", "/"))
            continue
        destination.parent.mkdir(parents=True, exist_ok=True)
        temporary = destination.with_name(destination.name + ".importing")
        try:
            shutil.copyfile(pack, temporary)
            os.replace(temporary, destination)
        except OSError:
            try:
                temporary.unlink()
            except OSError:
                pass
            raise
        copied.append(str(relative).replace("\\", "/"))
    return {"available": {str(key).replace("\\", "/"): str(value) for key, value in available.items()},
            "copied": copied, "skipped": skipped, "to_copy": to_copy}
