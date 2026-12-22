"""Where the game and its update are, and which version they are.

The same rules lived in four places (tools/probe_uncharted.py, the launcher, tools/install_update.py
and gow3_pc/scripts/game_update.py) and drifted: all four required sce_sys/param.sfo inside the
update folder, so a real 1.02 that kept none was dropped and the games ran 1.00 without a word
(24 Nov 2026, #322, #7). Now there is one implementation and the rest call it.
"""
import os
import re
from pathlib import Path

UPDATE_SUFFIXES = ("-patch", "-update", "_patch", "_update")

# Each executable reads its own data tree. Separate dumps (for example an Uncharted 3 folder
# that also contains the shared executables but only u3data) must not be mixed: the game asserts
# deep in shader/font loading when its data tree is absent. Give the player the reason instead.
GAME_DATA_DIRS = {
    "eboot.bin": "u1data",
    "big2-ps4_Shipping.elf": "u2data",
    "big3-ps4_Shipping.elf": "u3data",
}
GAME_TITLES = {
    "eboot.bin": "Uncharted: Drake's Fortune",
    "big2-ps4_Shipping.elf": "Uncharted 2: Among Thieves",
    "big3-ps4_Shipping.elf": "Uncharted 3: Drake's Deception",
}

# Files every complete base dump has in its data tree. The engine's shader/font loader asserts
# early (ingame-shaders.cpp) when bin.psarc/data.psarc are absent, so a folder that merely has
# an empty u1data/u2data/u3data directory is not usable either.
DATA_TREE_MARKERS = ("data.psarc", "build/main/bin.psarc")

# Uncharted 2's torch code as update 1.02 compiled it; 1.00 lays it out differently.
# (tools/probe_uncharted.py TORCH_FORWARD_PATCHES carries the same bytes.)
UPDATE_102_CODE = bytes.fromhex("488d05cc9fd5008b485084c974408a50")

# Uncharted 2's PlayerBase::UpdateFocus assert as version 1.00 compiled it.
UPDATE_100_CODE = bytes.fromhex(
    "c4e37904c900c5f0c2c900c5f850c183f80f7438e8a8d71a004885c07427488d3d4c9c8300"
    "488d354b998300488d155b9c8300488d0d7e99830041b84d0400004531c9ffd0cd41")


def is_game_dir(folder):
    """The dumped game: eboot.bin and sce_sys/param.sfo."""
    return bool(folder) and (Path(folder) / "eboot.bin").is_file() and \
        (Path(folder) / "sce_sys" / "param.sfo").is_file()


def missing_game_data(folder, executable):
    """Return a player-facing explanation when `folder` has no usable data tree for `executable`."""
    required = GAME_DATA_DIRS.get(executable)
    if not required or not folder:
        return None
    root = Path(folder)
    title = GAME_TITLES.get(executable, executable)
    tree = root / required
    if tree.is_dir():
        missing = [marker for marker in DATA_TREE_MARKERS if not (tree / marker).is_file()]
        if missing:
            return (f"The {required} folder for {title} is incomplete: it is missing "
                    f"{required}/{missing[0]}. Re-dump or re-extract the complete game/update "
                    f"so that {required} contains data.psarc and build/main/bin.psarc, then try again.")
        return None
    present = [name for name in GAME_DATA_DIRS.values() if (root / name).is_dir()]
    if present:
        return (f"The selected game folder has {', '.join(present)} but not {required}, so it "
                f"belongs to a different Uncharted game than {title}. Each game needs its own "
                f"dump folder containing {required}; select the folder with {required} and try again.")
    return (f"The selected game folder is missing {required}, the data files for {title}. "
            f"Select a complete game dump folder containing eboot.bin, sce_sys and {required}.")


_MISSING_DATA_OPEN = re.compile(r"open\(/app0/(u\dd?data)/[^)]*\)\s*->\s*not found")


def missing_data_crash(log_text, executable=None):
    """Recognise a boot crash caused by a missing/incomplete game data tree from boot.log.

    The engine logs `open(/app0/uNdata/... ) -> not found` and then hits its
    `ASSERTION: root` in `ndlib\\render\\ingame-shaders.cpp` (or a similar data assertion).
    Returns a player-facing explanation, or None for unrelated crashes/logs.
    """
    if not log_text:
        return None
    expected = GAME_DATA_DIRS.get(executable)
    missing_trees = set(_MISSING_DATA_OPEN.findall(log_text))
    if not missing_trees:
        return None
    # Normal logs also mention optional missing files. Only attribute the failure when the log
    # actually contains a fatal assertion/stop and the missing path belongs to this game's tree.
    fatal = "*** ASSERTION: root" in log_text or "ingame-shaders.cpp" in log_text
    if not fatal and "*** ASSERTION:" in log_text:
        # A different engine assertion is data-related only when the log also names one of the
        # required content files; this avoids blaming optional missing assets for a GPU crash.
        fatal = any(name in log_text for name in
                    ("files.json", "data.psarc", "bin.psarc", "/data/fonts/"))
    if not fatal:
        return None
    tree = expected if expected in missing_trees else next(iter(missing_trees))
    if expected and expected not in missing_trees:
        return None
    title = GAME_TITLES.get(executable)
    if not title:
        title = next((name for exe, name in GAME_TITLES.items()
                      if GAME_DATA_DIRS.get(exe) == tree), "The game")
    return (f"{title} stopped because its data files are missing or incomplete.\n\n"
            f"The game could not open files in /app0/{tree}/ and hit an engine data assertion. "
            f"Make sure your game folder contains a complete {tree} tree (including "
            f"{tree}/data.psarc and {tree}/build/main/bin.psarc), then try again. "
            "Re-dump the game or re-extract update 1.02 if those files are absent.")


def is_update_dir(folder):
    """An update (1.02): eboot.bin and sce_sys/. Its param.sfo is optional: an extracted update may
    keep none, and the base game supplies the region metadata."""
    return bool(folder) and (Path(folder) / "eboot.bin").is_file() and \
        (Path(folder) / "sce_sys").is_dir()


def update_siblings(game):
    """The folders next to the game named like it plus -patch/-update, with or without uroot."""
    game = Path(game)
    title = game.parent if game.name.lower() == "uroot" else game
    names = {title.name.lower() + suffix for suffix in UPDATE_SUFFIXES}
    try:
        siblings = [entry for entry in title.parent.iterdir() if entry.name.lower() in names]
    except OSError:
        return []
    return [path for entry in siblings for path in (entry / "uroot", entry)]


def find_update(game, chosen=""):
    """The update folder: `chosen` when given (a folder, or "0" for none), else the one next to the
    game named like it plus -patch/-update (any case), with or without uroot."""
    if chosen == "0":
        return None
    if chosen:
        candidates = [Path(chosen), Path(chosen) / "uroot"]
    else:
        candidates = update_siblings(game)
    for candidate in candidates:
        if is_update_dir(candidate):
            return candidate.resolve()
    return None


def _sfo(folder):
    """The folder's param.sfo values, or {} when it has none or cannot be read."""
    try:
        from patches import game_sfo
        return game_sfo(folder)
    except (ImportError, OSError, ValueError):
        return {}


def app_version(folder, fallback=None):
    """APP_VER of a game or update folder ("01.02"), or None when it cannot be read.

    01.02 when the executables are 1.02 although param.sfo says otherwise (dumps with the update
    merged in that kept the 1.00 param.sfo), and 01.00 when they are 1.00 although param.sfo says
    01.02 (26 Oct 2026, GitHub #148/#176: the launcher showed 1.02 and the games ran 1.00). `fallback`
    covers a folder without param.sfo, such as the update of #322/#7."""
    folder = Path(folder)
    version = _sfo(folder).get("APP_VER") or fallback
    try:
        code = (folder / "big2-ps4_Shipping.elf").read_bytes()
    except OSError:
        return version
    if (not version or version < "01.02") and UPDATE_102_CODE in code:
        return "01.02"
    if version and version >= "01.02" and UPDATE_100_CODE in code:
        return "01.00"
    return version
