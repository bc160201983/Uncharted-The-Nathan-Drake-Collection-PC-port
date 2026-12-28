"""Copies a Windows Python installation into the package (python/): the interpreter, the standard
library without tests and tools, Tkinter (DLLs, tcl), Pillow and privatebin with its runtime
dependencies (for permanent encrypted crash-log uploads). Players need no Python installed.

usage: copy_python.py <python home> <destination>
"""
import shutil
import sys
from pathlib import Path

SKIP_LIB = {"site-packages", "test", "tests", "idlelib", "ensurepip", "turtledemo", "__pycache__",
            "lib2to3", "venv", "pydoc_data"}
# Pillow for the launcher, plus the privatebin 0.3.0 runtime dependency closure
# (privatebin -> base58, cryptography -> cffi -> pycparser; httpx -> anyio, certifi, httpcore
# -> h11; idna; msgspec; typing_extensions). sniffio is not a dependency of current anyio/httpx.
SITE_PACKAGES = (
    "PIL",
    "privatebin",
    "base58",
    "certifi",
    "cffi",
    "cryptography",
    "h11",
    "httpcore",
    "httpx",
    "idna",
    "msgspec",
    "pycparser",
    "anyio",
)
SITE_FILES = ("typing_extensions.py",)
SITE_EXTENSIONS = ("_cffi_backend*.pyd",)


def main():
    home, dest = Path(sys.argv[1]), Path(sys.argv[2])
    dest.mkdir(parents=True, exist_ok=True)
    for pattern in ("python.exe", "pythonw.exe", "python3.dll", "python3*.dll", "vcruntime140*.dll",
                    "LICENSE.txt"):
        for path in home.glob(pattern):
            shutil.copy2(path, dest / path.name)
    for folder in ("DLLs", "tcl"):
        if (home / folder).exists():
            shutil.copytree(home / folder, dest / folder, dirs_exist_ok=True,
                            ignore=shutil.ignore_patterns("__pycache__"))

    def ignore_lib(directory, names):
        return {name for name in names if name in SKIP_LIB or name.endswith(".pyc")}

    shutil.copytree(home / "Lib", dest / "Lib", dirs_exist_ok=True, ignore=ignore_lib)
    site = home / "Lib" / "site-packages"
    dest_site = dest / "Lib" / "site-packages"
    missing = [package for package in SITE_PACKAGES if not (site / package).exists()]
    missing += [name for name in SITE_FILES if not (site / name).is_file()]
    missing += [pattern for pattern in SITE_EXTENSIONS if not any(site.glob(pattern))]
    if missing:
        sys.exit(f"Missing Python dependencies in {home}: {', '.join(missing)} "
                 "(pip install pillow privatebin)")
    for package in SITE_PACKAGES:
        shutil.copytree(site / package, dest_site / package, dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns("__pycache__"))
    for name in SITE_FILES:
        shutil.copy2(site / name, dest_site / name)
    for pattern in SITE_EXTENSIONS:
        for path in site.glob(pattern):
            shutil.copy2(path, dest_site / path.name)
    print(f"Python copied from {home}")


if __name__ == "__main__":
    main()
