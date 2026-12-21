#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Merge, inspect and validate LLVM IR PGO profiles for the gow3 PC port.

The Windows build (MSYS2 CLANG64, Clang) uses LLVM IR instrumentation:
GOW3_PGO=generate builds an instrumented runtime that writes .profraw snapshots, and
GOW3_PGO=use compiles with a merged profile. GCC builds keep their gcov (.gcda) flow.

Validation ideas are adapted from Mevlock's PGO work in Supermedo/uncharted_pc
(commits 6b41e7c, df8edb6, d34ca2b, 3c99d11; GPL-2.0-or-later):
  - strip checkout paths from local function names so a profile works in any worktree;
  - rename the libc++ ABI version tag in a copy of the profile for the current compiler;
  - count Clang's "hash mismatch" (changed/stale) and "no profile data" (new) functions
    from the build log, summarise them per file and optionally fail above a threshold.

Typical Windows training/use flow (from gow3_pc in an MSYS2 CLANG64 shell):
  GOW3_PGO=generate ./build.sh
  # run representative gameplay with:
  #   LLVM_PROFILE_FILE=D:/profiles/train-%p.profraw
  python tools/pgo_profile.py merge --output pgo/merged.profdata D:/profiles/train-*.profraw
  GOW3_PGO=use ./build.sh
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path

TOOL_VERSION = 1
METADATA_SCHEMA = 1
# libc++ mangles its ABI tag as B9 + three signature letters + six version digits, e.g.
# B9nqe230103 for _LIBCPP_VERSION 230103 (23.1.3).
LIBCXX_TAG_RE = re.compile(r"B9([a-z]{3})(\d{6})")
STALE_WARNING_RE = re.compile(
    r"^(?:clang[^:]*: )?warning: (?P<file>.+?): "
    r"function control flow change detected \(hash mismatch\) "
    r"(?P<func>.+?)(?: Hash = .*)?$"
)
ADDED_WARNING_RE = re.compile(
    r"^(?:clang[^:]*: )?warning: (?P<file>.+?): "
    r"no profile data available for function "
    r"(?P<func>.+?)(?: Hash = .*)?$"
)
TRAILING_WARNING_FLAG_RE = re.compile(r"\s+\[-W[^\]]+\]\s*$")
COMPILER_BASE_RE = re.compile(r"\b(?:clang|LLVM) version (\d+)\.(\d+)\b")
LIBCXX_VERSION_RE = re.compile(r"^#define _LIBCPP_VERSION (\d+)\s*$", re.MULTILINE)


class ProfileError(RuntimeError):
    """A user-facing profile/validation error."""


def _run_tool(tool: str, args: list[str], *, input_text: str | None = None) -> str:
    executable = shutil.which(tool)
    if not executable and (Path(tool).is_file() or Path(tool + ".exe").is_file()):
        executable = tool
    if not executable:
        raise ProfileError(f"{tool} was not found on PATH (set LLVM_PROFDATA or install LLVM tools)")
    try:
        result = subprocess.run(
            [executable, *args],
            input=input_text,
            text=True,
            encoding="utf-8",
            errors="replace",
            capture_output=True,
        )
    except OSError as exc:
        raise ProfileError(f"could not run {tool}: {exc}") from exc
    if result.returncode != 0:
        details = (result.stderr or result.stdout).strip()
        command = " ".join([Path(executable).name, *args])
        raise ProfileError(f"{command} failed (exit {result.returncode}): {details}")
    return result.stdout


def _first_line(text: str) -> str | None:
    for line in text.splitlines():
        if line.strip():
            return line.strip()
    return None


def compiler_version_line(compiler: str) -> str | None:
    executable = shutil.which(compiler) or compiler
    try:
        result = subprocess.run(
            [executable, "--version"], text=True, encoding="utf-8", errors="replace", capture_output=True
        )
    except OSError:
        return None
    if result.returncode != 0:
        return None
    return _first_line(result.stdout)


def detect_libcxx_version(compiler: str) -> str | None:
    """Return the compiler's _LIBCPP_VERSION, or None for libstdc++/MSVC STL.

    MSYS2 CLANG64's clang++ uses libc++ by default. Clang++ on Linux commonly uses
    libstdc++, and the MSVC-targeted LLVM toolchain uses MSVC's STL; neither defines
    _LIBCPP_VERSION unless explicitly selecting libc++.
    """
    executable = shutil.which(compiler) or compiler
    try:
        result = subprocess.run(
            [executable, "-x", "c++", "-dM", "-E", "-"],
            input="#include <version>\n",
            text=True,
            encoding="utf-8",
            errors="replace",
            capture_output=True,
        )
    except OSError:
        return None
    if result.returncode != 0:
        return None
    match = LIBCXX_VERSION_RE.search(result.stdout)
    return match.group(1) if match else None


def llvm_tool_version(tool: str) -> str | None:
    executable = shutil.which(tool) or tool
    try:
        result = subprocess.run(
            [executable, "--version"], text=True, encoding="utf-8", errors="replace", capture_output=True
        )
    except OSError:
        return None
    if result.returncode != 0:
        return None
    match = re.search(r"LLVM version (\S+)", result.stdout)
    return match.group(1) if match else None


def compiler_base(version_line: str | None) -> str | None:
    if not version_line:
        return None
    match = COMPILER_BASE_RE.search(version_line)
    return f"{match.group(1)}.{match.group(2)}" if match else None


def libcxx_base(version: str | None) -> str | None:
    if not version:
        return None
    return version[:-2] if len(version) >= 5 else version


def metadata_path(profile: Path) -> Path:
    return Path(str(profile) + ".json")


def atomic_write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.tmp-{os.getpid()}")
    try:
        temporary.write_bytes(data)
        os.replace(temporary, path)
    finally:
        try:
            temporary.unlink()
        except FileNotFoundError:
            pass


def atomic_write_text(path: Path, text: str) -> None:
    atomic_write_bytes(path, text.encode("utf-8"))


def parse_show_summary(text: str) -> dict[str, int | str | None]:
    patterns = {
        "total_functions": r"^Total functions:\s*(\d+)\s*$",
        "functions_shown": r"^Functions shown:\s*(\d+)\s*$",
        "total_blocks": r"^Total number of blocks:\s*(\d+)\s*$",
        "total_count": r"^Total count:\s*(\d+)\s*$",
        "max_function_count": r"^Maximum function count:\s*(\d+)\s*$",
        "max_internal_block_count": r"^Maximum internal block count:\s*(\d+)\s*$",
    }
    summary: dict[str, int | str | None] = {}
    for key, pattern in patterns.items():
        match = re.search(pattern, text, re.MULTILINE)
        summary[key] = int(match.group(1)) if match else None
    match = re.search(r"^Instrumentation level:\s*(\S+)", text, re.MULTILINE)
    summary["profile_kind"] = match.group(1) if match else None
    return summary


def show_summary(profile: Path, llvm_profdata: str) -> dict[str, int | str | None]:
    text = _run_tool(llvm_profdata, ["show", str(profile)])
    summary = parse_show_summary(text)
    if not summary.get("total_functions"):
        raise ProfileError(f"{profile} contains no profile functions")
    return summary


def inspect_profile(profile: Path, llvm_profdata: str) -> dict[str, int | str | None]:
    if not profile.is_file():
        raise ProfileError(f"profile not found: {profile}")
    summary = show_summary(profile, llvm_profdata)
    kind = summary.get("profile_kind")
    if kind and str(kind).upper() != "IR":
        raise ProfileError(
            f"{profile} is a {kind} instrumentation profile; GOW3_PGO=generate/use need an IR profile"
        )
    if not summary.get("total_blocks"):
        raise ProfileError(f"{profile} has no instrumented blocks")
    if not summary.get("total_count"):
        raise ProfileError(
            f"{profile} has zero execution counts; run the instrumented runtime on representative "
            "gameplay and check LLVM_PROFILE_FILE"
        )
    return summary


def parse_show_functions(text: str) -> list[dict[str, object]]:
    """Parse `llvm-profdata show --all-functions --counts` output."""
    functions: list[dict[str, object]] = []
    current: dict[str, object] | None = None
    for line in text.splitlines():
        if line.startswith("  ") and not line.startswith("    ") and line.rstrip().endswith(":"):
            name = line.rstrip()[:-1].strip()
            if name and name != "Counters:":
                current = {"name": name, "blocks": None}
                functions.append(current)
            continue
        if current is None:
            continue
        match = re.match(r"^\s+Block counts:\s*\[(.*)\]\s*$", line)
        if match:
            content = match.group(1).strip()
            current["blocks"] = [int(item) for item in content.split(",") if item.strip()]
    return functions


def profile_coverage(profile: Path, llvm_profdata: str) -> tuple[dict[str, int | str | None], dict[str, object]]:
    text = _run_tool(llvm_profdata, ["show", "--all-functions", "--counts", str(profile)])
    summary = parse_show_summary(text)
    functions = parse_show_functions(text)
    executed_functions = sum(
        1 for func in functions if func["blocks"] and any(int(count) > 0 for count in func["blocks"])
    )
    total_blocks = 0
    executed_blocks = 0
    for func in functions:
        blocks = func["blocks"] or []
        total_blocks += len(blocks)
        executed_blocks += sum(1 for count in blocks if int(count) > 0)
    ranked = sorted(
        (
            (sum(int(count) for count in (func["blocks"] or [])), str(func["name"]))
            for func in functions
        ),
        key=lambda item: (-item[0], item[1]),
    )
    stats: dict[str, object] = {
        "functions": len(functions),
        "executed_functions": executed_functions,
        "blocks": total_blocks,
        "executed_blocks": executed_blocks,
        "top": ranked,
    }
    return summary, stats


def normalize_source_path(raw: str) -> str:
    path = raw.strip().strip('"').replace("\\", "/")
    parts = [part for part in path.split("/") if part not in ("", ".")]
    for index in range(len(parts) - 1, -1, -1):
        if parts[index] == "gow3_pc" and index + 1 < len(parts):
            return "/".join(parts[index + 1 :])
    known = {"gpu", "src", "tools", "tests", "packaging", "third_party", "hdr"}
    for index in range(len(parts) - 1, -1, -1):
        if parts[index] in known and index + 1 < len(parts):
            return "/".join(parts[index:])
    return "/".join(parts)


def parse_build_log(text: str) -> dict[str, object]:
    stale = 0
    added = 0
    files: Counter[str] = Counter()
    functions: list[str] = []
    compiled_steps = 0
    for line in text.splitlines():
        if re.match(r"^\[\d+/\d+\]\s", line):
            compiled_steps += 1
            continue
        for kind, pattern in (("stale", STALE_WARNING_RE), ("added", ADDED_WARNING_RE)):
            match = pattern.match(line)
            if not match:
                continue
            source_file = normalize_source_path(match.group("file"))
            function = TRAILING_WARNING_FLAG_RE.sub("", match.group("func"))
            files[source_file] += 1
            functions.append(f"{kind}:{source_file}:{function}")
            if kind == "stale":
                stale += 1
            else:
                added += 1
            break
    return {
        "stale": stale,
        "added": added,
        "files": files,
        "functions": functions,
        "compiled_steps": compiled_steps,
    }


def restamp_profile_text(text: str, new_version: str) -> tuple[str, dict[str, str], int]:
    """Replace libc++ ABI tags with the same signature letters and `new_version` digits."""
    if not re.fullmatch(r"\d{6}", new_version):
        raise ProfileError(f"invalid _LIBCPP_VERSION value: {new_version!r} (expected six digits)")
    mapping: dict[str, str] = {}
    for match in LIBCXX_TAG_RE.finditer(text):
        letters, old_version = match.group(1), match.group(2)
        if old_version != new_version:
            mapping[match.group(0)] = f"B9{letters}{new_version}"
    if not mapping:
        return text, {}, 0
    alternation = re.compile("|".join(re.escape(tag) for tag in sorted(mapping, key=len, reverse=True)))
    new_text, count = alternation.subn(lambda match: mapping[match.group(0)], text)
    return new_text, mapping, count


def check_compatibility(
    metadata: dict[str, object] | None,
    current_compiler_line: str | None,
    current_libcxx: str | None,
    *,
    allow_mismatch: bool,
) -> list[str]:
    """Compare recorded compiler/libc++ stamps with the current toolchain.

    Patch-level compiler/libc++ changes are allowed (the ABI tag is restamped and Clang's
    warning summary reports any functions that really changed). Major/minor changes stop
    the build unless the caller explicitly allows them.
    """
    reports: list[str] = []
    if not metadata:
        return reports
    recorded = metadata.get("compiler") or {}
    if not isinstance(recorded, dict):
        raise ProfileError("profile metadata has an invalid 'compiler' section")
    recorded_line = recorded.get("version_line")
    recorded_base = recorded.get("base_version") or compiler_base(recorded_line if isinstance(recorded_line, str) else None)
    current_base = compiler_base(current_compiler_line)
    if isinstance(recorded_line, str) and recorded_line:
        if current_compiler_line:
            if recorded_line != current_compiler_line:
                if recorded_base and current_base and recorded_base != current_base and not allow_mismatch:
                    raise ProfileError(
                        "compiler version mismatch: profile was recorded with "
                        f"'{recorded_line}', current compiler is '{current_compiler_line}'. "
                        "Retrain the profile, or pass --allow-compiler-mismatch to try anyway."
                    )
                reports.append(
                    "compiler differs from the recording: recorded "
                    f"{recorded_base or 'unknown'}, current {current_base or 'unknown'}; "
                    "stale-function warnings will show whether the profile still matches"
                )
        else:
            reports.append("could not determine the current compiler version; stamp was not verified")
    recorded_libcxx = recorded.get("libcxx_version")
    if isinstance(recorded_libcxx, str) and recorded_libcxx:
        if not current_libcxx:
            if not allow_mismatch:
                raise ProfileError(
                    f"profile was recorded with libc++ {recorded_libcxx}, but the current compiler "
                    "has no _LIBCPP_VERSION (is it using libc++?). Retrain with the same toolchain, "
                    "or pass --allow-compiler-mismatch."
                )
            reports.append(
                f"profile was recorded with libc++ {recorded_libcxx}, current compiler has no libc++ version"
            )
        elif libcxx_base(recorded_libcxx) != libcxx_base(current_libcxx):
            if not allow_mismatch:
                raise ProfileError(
                    f"libc++ version mismatch: profile was recorded with {recorded_libcxx}, "
                    f"current compiler uses {current_libcxx}. Retrain the profile, or pass "
                    "--allow-compiler-mismatch to try anyway."
                )
            reports.append(
                f"libc++ version differs from the recording: recorded {recorded_libcxx}, "
                f"current {current_libcxx}; ABI tags will be restamped"
            )
        elif recorded_libcxx != current_libcxx:
            reports.append(
                f"libc++ patch version differs: recorded {recorded_libcxx}, current {current_libcxx}; "
                "ABI tags will be restamped"
            )
    return reports


def load_metadata(profile: Path, metadata_arg: str | None, *, require: bool) -> dict[str, object] | None:
    path = Path(metadata_arg) if metadata_arg else metadata_path(profile)
    if not path.is_file():
        message = f"provenance metadata not found at {path}"
        if require:
            raise ProfileError(message + " (record it with the merge command or pass --metadata)")
        print(f"PGO profile: note: {message}; compiler stamps are not verified", file=sys.stderr)
        return None
    try:
        metadata = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ProfileError(f"cannot read profile metadata {path}: {exc}") from exc
    if not isinstance(metadata, dict) or metadata.get("schema") != METADATA_SCHEMA:
        raise ProfileError(f"unsupported profile metadata format in {path}")
    return metadata


def evaluate_profile(
    profile: Path,
    *,
    llvm_profdata: str,
    compiler: str,
    libcxx_override: str | None,
    allow_mismatch: bool,
    require_metadata: bool,
    metadata_arg: str | None,
    temp_parent: Path | None = None,
) -> tuple[dict[str, int | str | None], bytes, list[str]]:
    """Validate a profile and return (summary, compiler-ready bytes, progress messages)."""
    summary = inspect_profile(profile, llvm_profdata)
    metadata = load_metadata(profile, metadata_arg, require=require_metadata)
    current_line = compiler_version_line(compiler)
    current_libcxx = libcxx_override if libcxx_override else detect_libcxx_version(compiler)
    if libcxx_override and not re.fullmatch(r"\d{6}", libcxx_override):
        raise ProfileError(f"invalid --libcxx-version value: {libcxx_override!r} (expected six digits)")
    reports = check_compatibility(metadata, current_line, current_libcxx, allow_mismatch=allow_mismatch)
    original = profile.read_bytes()
    prepared = original
    with tempfile.TemporaryDirectory(prefix="gow3-pgo-", dir=temp_parent) as temporary:
        temp_dir = Path(temporary)
        proftext = temp_dir / "profile.proftext"
        _run_tool(llvm_profdata, ["merge", "--text", str(profile), "-o", str(proftext)])
        text = proftext.read_text(encoding="utf-8", errors="surrogateescape")
        tags = sorted({match.group(0) for match in LIBCXX_TAG_RE.finditer(text)})
        old_versions = sorted({match.group(2) for match in LIBCXX_TAG_RE.finditer(text)})
        if tags:
            if not current_libcxx:
                reports.append(
                    "profile contains libc++ ABI tags, but the current compiler's _LIBCPP_VERSION "
                    "could not be detected; using the profile as recorded"
                )
            elif any(version != current_libcxx for version in old_versions):
                new_text, mapping, count = restamp_profile_text(text, current_libcxx)
                stamped_text = temp_dir / "stamped.proftext"
                stamped_text.write_text(new_text, encoding="utf-8", errors="surrogateescape")
                stamped_profile = temp_dir / "stamped.profdata"
                _run_tool(llvm_profdata, ["merge", "-o", str(stamped_profile), str(stamped_text)])
                stamped_summary = inspect_profile(stamped_profile, llvm_profdata)
                if (
                    stamped_summary.get("total_functions") != summary.get("total_functions")
                    or stamped_summary.get("total_blocks") != summary.get("total_blocks")
                ):
                    raise ProfileError(
                        "restamping libc++ ABI tags changed the profile's function/block count; "
                        "refusing to use the result"
                    )
                prepared = stamped_profile.read_bytes()
                old_list = ", ".join(old_versions)
                reports.append(
                    f"libc++ ABI names from {old_list} renamed for this compiler's {current_libcxx} "
                    f"({count} occurrences in {len(mapping)} tag(s))"
                )
            else:
                reports.append(f"libc++ ABI names already match this compiler ({current_libcxx})")
    return summary, prepared, reports


def expand_profile_inputs(arguments: list[str]) -> list[Path]:
    inputs: list[Path] = []
    seen: set[Path] = set()
    for argument in arguments:
        if any(character in argument for character in "*?["):
            matches = sorted(Path(match) for match in glob.glob(argument, recursive=True) if Path(match).is_file())
            if not matches:
                raise ProfileError(f"no profile files match {argument!r}")
        else:
            path = Path(argument)
            if path.is_dir():
                matches = sorted(candidate for candidate in path.rglob("*.profraw") if candidate.is_file())
                if not matches:
                    raise ProfileError(f"no .profraw files found in directory {path}")
            elif path.is_file():
                matches = [path]
            else:
                raise ProfileError(f"profile input not found: {argument}")
        for path in matches:
            resolved = path.resolve()
            if resolved in seen:
                continue
            seen.add(resolved)
            inputs.append(path)
    if not inputs:
        raise ProfileError("no profile inputs given")
    return inputs


def file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def cmd_merge(args: argparse.Namespace) -> int:
    inputs = expand_profile_inputs(args.inputs)
    for path in inputs:
        if path.stat().st_size == 0:
            raise ProfileError(f"profile input is empty: {path}")
    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = output.with_name(f".{output.name}.merge-{os.getpid()}")
    try:
        _run_tool(args.llvm_profdata, ["merge", "-o", str(temporary), *[str(path) for path in inputs]])
        summary = inspect_profile(temporary, args.llvm_profdata)
        if not summary.get("total_count"):
            raise ProfileError(
                "merged profile has zero execution counts; run the instrumented runtime on representative "
                "gameplay and check LLVM_PROFILE_FILE"
            )
        os.replace(temporary, output)
    finally:
        try:
            temporary.unlink()
        except FileNotFoundError:
            pass
    compiler = args.compiler or os.environ.get("GOW3_CLANGXX") or "clang++"
    version_line = compiler_version_line(compiler)
    libcxx_version = detect_libcxx_version(compiler)
    if not version_line:
        print(
            f"PGO profile: note: could not read compiler version from {compiler!r}; "
            "metadata will not carry a compiler stamp",
            file=sys.stderr,
        )
    metadata: dict[str, object] = {
        "schema": METADATA_SCHEMA,
        "tool_version": TOOL_VERSION,
        "created_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "profile_kind": summary.get("profile_kind"),
        "llvm_profdata_version": llvm_tool_version(args.llvm_profdata),
        "compiler": {
            "requested": compiler,
            "version_line": version_line,
            "base_version": compiler_base(version_line),
            "libcxx_version": libcxx_version,
        },
        "profile": {
            "sha256": file_sha256(output),
            "total_functions": summary.get("total_functions"),
            "total_blocks": summary.get("total_blocks"),
            "total_count": summary.get("total_count"),
        },
        "inputs": [
            {"name": path.name, "size": path.stat().st_size, "sha256": file_sha256(path)} for path in inputs
        ],
    }
    sidecar = Path(args.metadata) if args.metadata else metadata_path(output)
    atomic_write_text(sidecar, json.dumps(metadata, indent=2, sort_keys=True) + "\n")
    print(
        f"PGO profile: merged {len(inputs)} input(s) into {output}: "
        f"{summary.get('total_functions')} functions, {summary.get('total_blocks')} blocks, "
        f"total count {summary.get('total_count')}"
    )
    if version_line:
        print(
            f"PGO profile: stamp written to {sidecar}: {version_line}, "
            f"libc++ {libcxx_version or 'not used'}"
        )
    else:
        print(f"PGO profile: stamp written to {sidecar} without a compiler version")
    return 0


def cmd_summary(args: argparse.Namespace) -> int:
    profile = Path(args.profile)
    summary, stats = profile_coverage(profile, args.llvm_profdata)
    functions = int(stats["functions"])
    executed_functions = int(stats["executed_functions"])
    blocks = int(stats["blocks"])
    executed_blocks = int(stats["executed_blocks"])

    def percent(part: int, whole: int) -> float:
        return 100.0 * part / whole if whole else 0.0

    print(f"Profile: {profile}")
    if summary.get("profile_kind"):
        print(f"Instrumentation: {summary['profile_kind']}")
    print(
        f"Functions: {functions} total, {executed_functions} executed "
        f"({percent(executed_functions, functions):.1f}%), "
        f"{functions - executed_functions} never executed"
    )
    print(
        f"Blocks: {blocks} total, {executed_blocks} executed "
        f"({percent(executed_blocks, blocks):.1f}%), {blocks - executed_blocks} never executed"
    )
    print(f"Total count: {summary.get('total_count')}; maximum function count: {summary.get('max_function_count')}")
    top_count = int(args.top)
    if top_count > 0:
        print(f"Top {top_count} functions by count:")
        for count, name in stats["top"][:top_count]:
            print(f"  {count:>12}  {name}")
    return 0


def cmd_validate(args: argparse.Namespace) -> int:
    profile = Path(args.profile)
    summary, _prepared, reports = evaluate_profile(
        profile,
        llvm_profdata=args.llvm_profdata,
        compiler=args.clangxx,
        libcxx_override=args.libcxx_version,
        allow_mismatch=args.allow_compiler_mismatch,
        require_metadata=args.require_metadata,
        metadata_arg=args.metadata,
    )
    for report in reports:
        print(f"PGO profile: {report}", file=sys.stderr)
    print(
        f"PGO profile: {profile} is valid: {summary.get('total_functions')} functions, "
        f"{summary.get('total_blocks')} blocks, total count {summary.get('total_count')}"
    )
    return 0


def cmd_prepare(args: argparse.Namespace) -> int:
    profile = Path(args.profile)
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    summary, prepared, reports = evaluate_profile(
        profile,
        llvm_profdata=args.llvm_profdata,
        compiler=args.clangxx,
        libcxx_override=args.libcxx_version,
        allow_mismatch=args.allow_compiler_mismatch,
        require_metadata=args.require_metadata,
        metadata_arg=args.metadata,
        temp_parent=out_dir,
    )
    for report in reports:
        print(f"PGO profile: {report}", file=sys.stderr)
    digest = hashlib.sha256(prepared).hexdigest()[:16]
    target = out_dir / f"profile-{digest}.profdata"
    if not target.is_file() or target.read_bytes() != prepared:
        atomic_write_bytes(target, prepared)
    print(
        f"PGO profile: {summary.get('total_functions')} functions, {summary.get('total_blocks')} blocks, "
        f"total count {summary.get('total_count')}; compiler-ready copy: {target}",
        file=sys.stderr,
    )
    # build.sh captures stdout: it is only the path of the compiler-ready profile.
    print(target.as_posix())
    return 0


def cmd_check_log(args: argparse.Namespace) -> int:
    log_path = Path(args.log)
    if not log_path.is_file():
        raise ProfileError(f"build log not found: {log_path}")
    profile = Path(args.profile)
    summary = inspect_profile(profile, args.llvm_profdata)
    profiled = int(summary.get("total_functions") or 0)
    parsed = parse_build_log(log_path.read_text(encoding="utf-8", errors="replace"))
    stale = int(parsed["stale"])
    added = int(parsed["added"])
    steps = int(parsed["compiled_steps"])
    unmatched = stale + added
    ratio = 100.0 * unmatched / profiled if profiled else 0.0
    print(
        f"PGO profile: {stale} functions changed and {added} are new since the profile, "
        f"in the {steps} steps built now ({ratio:.1f}% of the {profiled} profiled)"
    )
    files: Counter[str] = parsed["files"]
    top_count = int(args.top)
    for source_file, count in sorted(files.items(), key=lambda item: (-item[1], item[0]))[:top_count]:
        print(f"  {count} {source_file}")
    limit = args.max_unmatched
    if limit is not None:
        if limit < 0:
            raise ProfileError("--max-unmatched must be zero or positive")
        if profiled and ratio > limit + 1e-9:
            print(
                f"PGO profile: {ratio:.1f}% of the profiled functions are changed or new, more than the "
                f"{limit:g}% allowed (GOW3_PGO_MAX_UNMATCHED): build stopped; retrain the profile",
                file=sys.stderr,
            )
            return 3
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Merge, inspect and validate LLVM IR PGO profiles for the gow3 port's Clang builds "
            "(Windows release training/use and other Clang builds)."
        ),
        epilog=(
            "Windows training flow (MSYS2 CLANG64 shell, from gow3_pc):\n"
            "  1. GOW3_PGO=generate ./build.sh\n"
            "  2. Run representative gameplay with LLVM_PROFILE_FILE=D:/profiles/train-%p.profraw\n"
            "     (the instrumented runtime writes snapshots every 30 s and at normal exit).\n"
            "  3. python tools/pgo_profile.py merge --output pgo/merged.profdata D:/profiles/train-*.profraw\n"
            "  4. GOW3_PGO=use ./build.sh   (validates stamps + stale functions and fails above\n"
            "     GOW3_PGO_MAX_UNMATCHED, default 10%; set it empty to only report).\n"
            "Profiles and stamps are build artifacts under ignored pgo/ and out/pgo/; commit them only\n"
            "after a representative run has been verified. Validation ideas adapted from Mevlock's\n"
            "Supermedo/uncharted_pc PGO commits (6b41e7c, df8edb6, d34ca2b, 3c99d11; GPL-2.0-or-later)."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--llvm-profdata",
        default=os.environ.get("LLVM_PROFDATA", "llvm-profdata"),
        help="llvm-profdata executable (default: $LLVM_PROFDATA or llvm-profdata)",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    merge = subparsers.add_parser(
        "merge",
        help="merge raw .profraw inputs into one .profdata and write its provenance stamp",
        description=(
            "Merge raw profile files (or directories of .profraw files) with llvm-profdata and write "
            "a <output>.json stamp recording the compiler, libc++ version, llvm-profdata version and "
            "input digests. The merged profile and its stamp stay local build artifacts."
        ),
    )
    merge.add_argument("inputs", nargs="+", help=".profraw files, directories or glob patterns to merge")
    merge.add_argument("-o", "--output", required=True, help="merged output path (e.g. pgo/merged.profdata)")
    merge.add_argument("--metadata", help="stamp output path (default: <output>.json)")
    merge.add_argument("--compiler", help="compiler used to record the stamp (default: $GOW3_CLANGXX or clang++)")
    merge.set_defaults(func=cmd_merge)

    summary = subparsers.add_parser(
        "summary", help="summarize function/block coverage of a merged profile",
        description="Show how many instrumented functions and blocks were executed and the hottest functions.",
    )
    summary.add_argument("profile", help="merged .profdata profile")
    summary.add_argument("--top", type=int, default=10, help="number of hottest functions to list (default: 10)")
    summary.set_defaults(func=cmd_summary)

    validate = subparsers.add_parser(
        "validate", help="validate a profile and its compiler/libc++ provenance stamps",
        description=(
            "Check that a profile is readable IR instrumentation data, compare its compiler/libc++ "
            "stamp with the current toolchain, and dry-run libc++ ABI-tag restamping without writing "
            "anything. Major/minor compiler changes fail unless --allow-compiler-mismatch is given."
        ),
    )
    validate.add_argument("profile", help="merged .profdata profile")
    validate.add_argument("--metadata", help="provenance stamp path (default: <profile>.json)")
    validate.add_argument("--clangxx", default=os.environ.get("GOW3_CLANGXX", "clang++"), help="current clang++ compiler")
    validate.add_argument("--libcxx-version", help="override detected _LIBCPP_VERSION (six digits)")
    validate.add_argument("--allow-compiler-mismatch", action="store_true", help="continue despite major/minor stamp mismatch")
    validate.add_argument("--require-metadata", action="store_true", help="fail when the provenance stamp is missing")
    validate.set_defaults(func=cmd_validate)

    prepare = subparsers.add_parser(
        "prepare", help="validate + restamp a profile into out/pgo for -fprofile-use",
        description=(
            "Validate a profile like 'validate', rename its libc++ ABI version tags for the current "
            "compiler when needed, and write a content-addressed copy under --out-dir. The copy's "
            "path changes with its contents, which makes Ninja recompile when the profile changes. "
            "Only the resulting path is printed on stdout; diagnostics go to stderr."
        ),
    )
    prepare.add_argument("profile", help="merged .profdata profile")
    prepare.add_argument("--out-dir", default="out/pgo", help="directory for the compiler-ready copy (default: out/pgo)")
    prepare.add_argument("--metadata", help="provenance stamp path (default: <profile>.json)")
    prepare.add_argument("--clangxx", default=os.environ.get("GOW3_CLANGXX", "clang++"), help="current clang++ compiler")
    prepare.add_argument("--libcxx-version", help="override detected _LIBCPP_VERSION (six digits)")
    prepare.add_argument("--allow-compiler-mismatch", action="store_true", help="continue despite major/minor stamp mismatch")
    prepare.add_argument("--require-metadata", action="store_true", help="fail when the provenance stamp is missing")
    prepare.set_defaults(func=cmd_prepare)

    check = subparsers.add_parser(
        "check-log",
        help="count stale/new functions from a build log and enforce the unmatched threshold",
        description=(
            "Parse Clang's 'function control flow change detected (hash mismatch)' and 'no profile "
            "data available for function' warnings from a GOW3_PGO=use build log. Reports stale/new "
            "counts, the percentage of the profiled functions involved and the files with most hits. "
            "With --max-unmatched, exits 3 above the limit (build.sh maps this to a failed build)."
        ),
    )
    check.add_argument("--log", required=True, help="build log path (e.g. out/gpu-build.log)")
    check.add_argument("--profile", required=True, help="profile whose total function count is the denominator")
    check.add_argument("--max-unmatched", type=float, help="maximum allowed percentage of profiled functions")
    check.add_argument("--top", type=int, default=5, help="number of files to list (default: 5)")
    check.set_defaults(func=cmd_check_log)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except ProfileError as exc:
        print(f"pgo_profile.py: error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
