# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for gow3_pc/tools/pgo_profile.py.

The CLI tests use the real llvm-profdata when it is available (MSYS2 CLANG64 and CI
have it) and otherwise only the pure parsing/stamping tests run.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS_DIR))
import pgo_profile  # noqa: E402

LLVM_PROFDATA = os.environ.get("LLVM_PROFDATA") or shutil.which("llvm-profdata")
CLANGXX = os.environ.get("GOW3_CLANGXX") or shutil.which("clang++")


def profile_text(functions):
    """Build an IR profile text file from [(name, hash, [counter values]), ...]."""
    lines = ["# IR level Instrumentation Flag", ":ir"]
    for name, func_hash, counters in functions:
        lines.extend(
            [
                name,
                "# Func Hash:",
                str(func_hash),
                "# Num Counters:",
                str(len(counters)),
                "# Counter Values:",
                *[str(count) for count in counters],
                "",
            ]
        )
    return "\n".join(lines) + "\n"


def merge_text_to_binary(llvm_profdata: str, text_path: Path, output: Path) -> None:
    result = subprocess.run(
        [llvm_profdata, "merge", "-o", str(output), str(text_path)],
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
    )
    if result.returncode != 0:
        raise AssertionError(f"llvm-profdata merge failed: {result.stderr}")


def show_functions(llvm_profdata: str, profile: Path) -> str:
    result = subprocess.run(
        [llvm_profdata, "show", "--all-functions", str(profile)],
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
        check=True,
    )
    return result.stdout


def run_cli(argv: list[str]) -> tuple[int, str, str]:
    stdout = io.StringIO()
    stderr = io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        code = pgo_profile.main(argv)
    return code, stdout.getvalue(), stderr.getvalue()


class ParserTests(unittest.TestCase):
    def test_show_summary_parser(self):
        text = "\n".join(
            [
                "Instrumentation level: IR  entry_first = 0  instrument_loop_entries = 0",
                "Functions shown: 3",
                "Total functions: 7",
                "Maximum function count: 5",
                "Maximum internal block count: 1",
                "Total number of blocks: 10",
                "Total count: 19",
            ]
        )
        summary = pgo_profile.parse_show_summary(text)
        self.assertEqual(summary["profile_kind"], "IR")
        self.assertEqual(summary["total_functions"], 7)
        self.assertEqual(summary["total_blocks"], 10)
        self.assertEqual(summary["total_count"], 19)
        self.assertEqual(summary["max_function_count"], 5)

    def test_show_functions_parser(self):
        text = "\n".join(
            [
                "Counters:",
                "  main:",
                "    Hash: 0x0a4d0ad3efffffff",
                "    Counters: 2",
                "    Block counts: [5, 1]",
                "  never_called:",
                "    Hash: 0x0a4d0ad3efffffff",
                "    Counters: 1",
                "    Block counts: [0]",
                "  main.cpp;?static_helper@@YAHH@Z:",
                "    Block counts: [2, 0]",
                "Instrumentation level: IR  entry_first = 0  instrument_loop_entries = 0",
                "Total functions: 3",
            ]
        )
        functions = pgo_profile.parse_show_functions(text)
        self.assertEqual([function["name"] for function in functions], ["main", "never_called", "main.cpp;?static_helper@@YAHH@Z"])
        self.assertEqual(functions[0]["blocks"], [5, 1])
        self.assertEqual(functions[1]["blocks"], [0])
        self.assertEqual(functions[2]["blocks"], [2, 0])

    def test_normalize_source_path(self):
        cases = {
            r"D:\repo\gow3_pc\gpu\shim\gow3gpu.cpp": "gpu/shim/gow3gpu.cpp",
            "D:/repo/gow3_pc/src/probe.c": "src/probe.c",
            "/home/user/worktrees/x/gow3_pc/gpu/shim/gow3gpu.cpp": "gpu/shim/gow3gpu.cpp",
            "/tmp/build/gpu/shim/other.cpp": "gpu/shim/other.cpp",
            "gpu/shim/relative.cpp": "gpu/shim/relative.cpp",
            "./src/runtime.c": "src/runtime.c",
            "main.cpp": "main.cpp",
        }
        for raw, expected in cases.items():
            with self.subTest(raw=raw):
                self.assertEqual(pgo_profile.normalize_source_path(raw), expected)

    def test_build_log_parser_counts_stale_new_and_steps(self):
        log = "\n".join(
            [
                "[1/8] Building CXX object CMakeFiles/gow3gpu.dir/shim/gow3gpu.cpp.obj",
                r"warning: D:\repo\gow3_pc\gpu\shim\gow3gpu.cpp: function control flow change detected (hash mismatch) old_func Hash = 1 up to 2 count discarded [-Wbackend-plugin]",
                "warning: /home/user/wt/gow3_pc/src/probe.c: no profile data available for function new_func Hash = 2 up to 0 count discarded [-Wbackend-plugin]",
                "warning: /tmp/build/gpu/shim/other.cpp: no profile data available for function another_new Hash = 3 [-Wbackend-plugin]",
                "3 warnings generated.",
                "[2/8] Linking CXX executable gow3-probe.exe",
            ]
        )
        parsed = pgo_profile.parse_build_log(log)
        self.assertEqual(parsed["stale"], 1)
        self.assertEqual(parsed["added"], 2)
        self.assertEqual(parsed["compiled_steps"], 2)
        self.assertEqual(
            dict(parsed["files"]),
            {"gpu/shim/gow3gpu.cpp": 1, "src/probe.c": 1, "gpu/shim/other.cpp": 1},
        )
        self.assertEqual(
            parsed["functions"],
            [
                "stale:gpu/shim/gow3gpu.cpp:old_func",
                "added:src/probe.c:new_func",
                "added:gpu/shim/other.cpp:another_new",
            ],
        )

    def test_build_log_parser_ignores_unrelated_warnings(self):
        log = "\n".join(
            [
                "warning: gpu/shim/x.cpp: unused variable foo [-Wunused-variable]",
                "warning: src/y.c: function control flow change detected but not a profile warning",
                "FAILED: something",
            ]
        )
        parsed = pgo_profile.parse_build_log(log)
        self.assertEqual(parsed["stale"], 0)
        self.assertEqual(parsed["added"], 0)
        self.assertEqual(parsed["compiled_steps"], 0)
        self.assertFalse(parsed["files"])

    def test_restamp_profile_text_replaces_only_version_digits(self):
        text = "\n".join(
            [
                "_ZNSt3__1B9nqe2301034testEv",
                "_ZNSt3__1B9nqe2301036helperEv",
                "_ZNSt3__1B9xyz2401013oldEv",
                "already_B9nqe230107",
                "not_a_tag_B9abc23010",
            ]
        )
        new_text, mapping, count = pgo_profile.restamp_profile_text(text, "230107")
        self.assertEqual(count, 3)
        self.assertEqual(mapping, {"B9nqe230103": "B9nqe230107", "B9xyz240101": "B9xyz230107"})
        self.assertIn("_ZNSt3__1B9nqe2301074testEv", new_text)
        self.assertIn("_ZNSt3__1B9nqe2301076helperEv", new_text)
        self.assertIn("_ZNSt3__1B9xyz2301073oldEv", new_text)
        self.assertIn("already_B9nqe230107", new_text)
        self.assertIn("not_a_tag_B9abc23010", new_text)
        same_text, same_mapping, same_count = pgo_profile.restamp_profile_text(new_text, "230107")
        self.assertEqual((same_text, same_mapping, same_count), (new_text, {}, 0))
        with self.assertRaises(pgo_profile.ProfileError):
            pgo_profile.restamp_profile_text(text, "2301")

    def test_compiler_and_libcxx_base_parsing(self):
        line = "clang version 23.1.7 (https://github.com/llvm/llvm-project 6532c21545b74e8dbc62183785d397da73e2442e)"
        self.assertEqual(pgo_profile.compiler_base(line), "23.1")
        self.assertEqual(pgo_profile.compiler_base("LLVM version 23.1.7"), "23.1")
        self.assertIsNone(pgo_profile.compiler_base("gcc (GCC) 14.2.0"))
        self.assertEqual(pgo_profile.libcxx_base("230107"), "2301")

    def test_compatibility_checks_compiler_and_libcxx(self):
        metadata = {
            "compiler": {
                "version_line": "clang version 23.1.7 (recorded)",
                "base_version": "23.1",
                "libcxx_version": "230103",
            }
        }
        same = pgo_profile.check_compatibility(
            metadata, "clang version 23.1.7 (recorded)", "230103", allow_mismatch=False
        )
        self.assertEqual(same, [])
        patch = pgo_profile.check_compatibility(
            metadata, "clang version 23.1.8 (new)", "230104", allow_mismatch=False
        )
        self.assertTrue(any("compiler differs" in report for report in patch))
        self.assertTrue(any("libc++ patch version differs" in report for report in patch))
        with self.assertRaises(pgo_profile.ProfileError):
            pgo_profile.check_compatibility(metadata, "clang version 24.1.0 (new)", "230103", allow_mismatch=False)
        with self.assertRaises(pgo_profile.ProfileError):
            pgo_profile.check_compatibility(metadata, "clang version 23.1.7 (recorded)", "240101", allow_mismatch=False)
        with self.assertRaises(pgo_profile.ProfileError):
            pgo_profile.check_compatibility(metadata, "clang version 23.1.7 (recorded)", None, allow_mismatch=False)
        allowed = pgo_profile.check_compatibility(
            metadata, "clang version 24.1.0 (new)", "240101", allow_mismatch=True
        )
        self.assertTrue(any("compiler differs" in report for report in allowed))
        self.assertTrue(any("libc++ version differs" in report for report in allowed))
        self.assertEqual(pgo_profile.check_compatibility(None, "anything", None, allow_mismatch=False), [])


@unittest.skipUnless(LLVM_PROFDATA, "llvm-profdata is not available")
class ProfileToolTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.dir = Path(self.temporary.name)
        self.llvm = LLVM_PROFDATA

    def tearDown(self):
        self.temporary.cleanup()

    def make_raw(self, name: str, functions) -> Path:
        text = self.dir / f"{name}.proftext"
        raw = self.dir / f"{name}.profdata"
        text.write_text(profile_text(functions), encoding="utf-8")
        merge_text_to_binary(self.llvm, text, raw)
        return raw

    def test_merge_writes_profile_and_provenance_stamp(self):
        raw = self.make_raw(
            "raw",
            [
                ("hot_function", 111, [9, 1]),
                ("cold_function", 222, [0]),
            ],
        )
        output = self.dir / "pgo" / "merged.profdata"
        code, stdout, stderr = run_cli(
            [
                "--llvm-profdata",
                self.llvm,
                "merge",
                "--output",
                str(output),
                "--compiler",
                CLANGXX or "clang++",
                str(raw),
            ]
        )
        self.assertEqual(code, 0, stderr)
        self.assertTrue(output.is_file())
        self.assertIn("2 functions", stdout)
        stamp_path = Path(str(output) + ".json")
        self.assertTrue(stamp_path.is_file())
        stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
        self.assertEqual(stamp["schema"], 1)
        self.assertEqual(stamp["profile_kind"], "IR")
        self.assertEqual(stamp["profile"]["total_functions"], 2)
        self.assertEqual(stamp["profile"]["total_count"], 10)
        self.assertEqual(stamp["inputs"][0]["name"], raw.name)
        self.assertEqual(stamp["inputs"][0]["size"], raw.stat().st_size)
        if CLANGXX:
            self.assertTrue(stamp["compiler"]["version_line"])
            self.assertRegex(stamp["compiler"]["base_version"], r"^\d+\.\d+$")

    def test_merge_accepts_directory_and_deduplicates_inputs(self):
        raw_one = self.make_raw("one", [("a", 1, [4])])
        raw_two = self.make_raw("two", [("b", 2, [6])])
        subdir = self.dir / "raws"
        subdir.mkdir()
        shutil.copy2(raw_one, subdir / "one.profraw")
        shutil.copy2(raw_two, subdir / "two.profraw")
        output = self.dir / "merged.profdata"
        code, _stdout, stderr = run_cli(
            [
                "--llvm-profdata",
                self.llvm,
                "merge",
                "-o",
                str(output),
                str(subdir),
                str(subdir / "one.profraw"),
            ]
        )
        self.assertEqual(code, 0, stderr)
        summary = pgo_profile.show_summary(output, self.llvm)
        self.assertEqual(summary["total_functions"], 2)
        self.assertEqual(summary["total_count"], 10)

    def test_merge_rejects_bad_inputs_and_zero_counts(self):
        empty = self.dir / "empty.profraw"
        empty.write_bytes(b"")
        code, _stdout, stderr = run_cli(["--llvm-profdata", self.llvm, "merge", "-o", str(self.dir / "x"), str(empty)])
        self.assertEqual(code, 1)
        self.assertIn("empty", stderr)
        code, _stdout, stderr = run_cli(
            ["--llvm-profdata", self.llvm, "merge", "-o", str(self.dir / "x"), str(self.dir / "missing.profraw")]
        )
        self.assertEqual(code, 1)
        self.assertIn("not found", stderr)
        zero = self.make_raw("zero_raw", [("never_run", 1, [0, 0])])
        output = self.dir / "zero.profdata"
        code, _stdout, stderr = run_cli(["--llvm-profdata", self.llvm, "merge", "-o", str(output), str(zero)])
        self.assertEqual(code, 1)
        self.assertIn("zero execution counts", stderr)
        self.assertFalse(output.exists())

    def test_summary_reports_function_and_block_coverage(self):
        raw = self.make_raw(
            "coverage",
            [
                ("hot", 1, [9, 3]),
                ("warm", 2, [0, 2]),
                ("cold", 3, [0, 0]),
            ],
        )
        profile = self.dir / "coverage.profdata"
        code, _stdout, stderr = run_cli(["--llvm-profdata", self.llvm, "merge", "-o", str(profile), str(raw)])
        self.assertEqual(code, 0, stderr)
        code, stdout, stderr = run_cli(["--llvm-profdata", self.llvm, "summary", str(profile), "--top", "2"])
        self.assertEqual(code, 0, stderr)
        self.assertIn("Instrumentation: IR", stdout)
        self.assertIn("Functions: 3 total, 2 executed (66.7%), 1 never executed", stdout)
        self.assertIn("Blocks: 6 total, 3 executed (50.0%), 3 never executed", stdout)
        self.assertIn("Total count: 14", stdout)
        self.assertIn("hot", stdout)
        self.assertIn("warm", stdout)
        self.assertNotIn("  cold", stdout)

    def test_prepare_restamps_libcxx_tags_in_content_addressed_copy(self):
        text = self.dir / "libcxx.proftext"
        raw = self.dir / "libcxx_raw.profdata"
        text.write_text(
            "\n".join(
                [
                    "# IR level Instrumentation Flag",
                    ":ir",
                    "_ZNSt3__1B9nqe2301034testEv",
                    "# Func Hash:",
                    "123456789",
                    "# Num Counters:",
                    "2",
                    "# Counter Values:",
                    "7",
                    "0",
                    "",
                    "_ZNSt3__1B9nqe2301036helperEv",
                    "# Func Hash:",
                    "987654321",
                    "# Num Counters:",
                    "1",
                    "# Counter Values:",
                    "3",
                    "",
                    "plain_function",
                    "# Func Hash:",
                    "555555555",
                    "# Num Counters:",
                    "1",
                    "# Counter Values:",
                    "1",
                    "",
                ]
            ),
            encoding="utf-8",
        )
        merge_text_to_binary(self.llvm, text, raw)
        profile = self.dir / "merged.profdata"
        compiler = CLANGXX or "clang++"
        code, _stdout, stderr = run_cli(
            ["--llvm-profdata", self.llvm, "merge", "-o", str(profile), "--compiler", compiler, str(raw)]
        )
        self.assertEqual(code, 0, stderr)
        stamp_path = Path(str(profile) + ".json")
        stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
        # Simulate a profile recorded with libc++ 23.1.3 while the current MSYS2 clang uses 23.1.7.
        stamp["compiler"]["libcxx_version"] = "230103"
        stamp_path.write_text(json.dumps(stamp), encoding="utf-8")
        original = profile.read_bytes()
        out_dir = self.dir / "out" / "pgo"
        code, stdout, stderr = run_cli(
            [
                "--llvm-profdata",
                self.llvm,
                "prepare",
                str(profile),
                "--out-dir",
                str(out_dir),
                "--clangxx",
                compiler,
                "--libcxx-version",
                "230107",
            ]
        )
        self.assertEqual(code, 0, stderr)
        self.assertIn("renamed for this compiler's 230107", stderr)
        self.assertEqual(profile.read_bytes(), original)
        prepared = Path(stdout.strip())
        self.assertTrue(prepared.is_file())
        self.assertEqual(prepared.parent, out_dir)
        self.assertRegex(prepared.name, r"^profile-[0-9a-f]{16}\.profdata$")
        shown = show_functions(self.llvm, prepared)
        self.assertIn("B9nqe2301074testEv", shown)
        self.assertIn("B9nqe2301076helperEv", shown)
        self.assertNotIn("230103", shown)
        self.assertIn("plain_function", shown)
        # Same input and compiler -> same content-addressed path. A changed profile produces a new path.
        code, stdout_again, _stderr = run_cli(
            [
                "--llvm-profdata",
                self.llvm,
                "prepare",
                str(profile),
                "--out-dir",
                str(out_dir),
                "--clangxx",
                compiler,
                "--libcxx-version",
                "230107",
            ]
        )
        self.assertEqual(code, 0)
        self.assertEqual(Path(stdout_again.strip()), prepared)
        code, validate_stdout, validate_stderr = run_cli(
            [
                "--llvm-profdata",
                self.llvm,
                "validate",
                str(profile),
                "--clangxx",
                compiler,
                "--libcxx-version",
                "230107",
            ]
        )
        self.assertEqual(code, 0, validate_stderr)
        self.assertIn("renamed for this compiler's 230107", validate_stderr)
        self.assertIn("is valid: 3 functions", validate_stdout)

    def test_prepare_rejects_major_libcxx_mismatch_unless_allowed(self):
        raw = self.make_raw("libcxx_raw2", [("_ZNSt3__1B9nqe2201033fooEv", 10, [5, 1])])
        profile = self.dir / "libcxx2.profdata"
        code, _stdout, stderr = run_cli(
            ["--llvm-profdata", self.llvm, "merge", "-o", str(profile), "--compiler", CLANGXX or "clang++", str(raw)]
        )
        self.assertEqual(code, 0, stderr)
        stamp_path = Path(str(profile) + ".json")
        stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
        stamp["compiler"]["libcxx_version"] = "220103"
        stamp_path.write_text(json.dumps(stamp), encoding="utf-8")
        out_dir = self.dir / "out_bad"
        base_args = [
            "--llvm-profdata",
            self.llvm,
            "prepare",
            str(profile),
            "--out-dir",
            str(out_dir),
            "--clangxx",
            CLANGXX or "clang++",
            "--libcxx-version",
            "230107",
        ]
        code, _stdout, stderr = run_cli(base_args)
        self.assertEqual(code, 1)
        self.assertIn("libc++ version mismatch", stderr)
        code, stdout, stderr = run_cli([*base_args, "--allow-compiler-mismatch"])
        self.assertEqual(code, 0, stderr)
        self.assertTrue(Path(stdout.strip()).is_file())
        shown = show_functions(self.llvm, Path(stdout.strip()))
        self.assertIn("B9nqe2301073fooEv", shown)

    def test_validate_requires_metadata_only_when_requested(self):
        raw = self.make_raw("nometa", [("f", 1, [2, 1])])
        profile = self.dir / "nometa.profdata"
        code, _stdout, stderr = run_cli(["--llvm-profdata", self.llvm, "merge", "-o", str(profile), str(raw)])
        self.assertEqual(code, 0, stderr)
        Path(str(profile) + ".json").unlink()
        code, _stdout, stderr = run_cli(["--llvm-profdata", self.llvm, "validate", str(profile)])
        self.assertEqual(code, 0, stderr)
        self.assertIn("provenance metadata not found", stderr)
        code, _stdout, stderr = run_cli(
            ["--llvm-profdata", self.llvm, "validate", str(profile), "--require-metadata"]
        )
        self.assertEqual(code, 1)
        self.assertIn("provenance metadata not found", stderr)

    @unittest.skipUnless(CLANGXX, "clang++ is not available")
    def test_prepare_rejects_compiler_major_minor_mismatch(self):
        raw = self.make_raw("compiler", [("f", 1, [2, 1])])
        profile = self.dir / "compiler.profdata"
        code, _stdout, stderr = run_cli(
            ["--llvm-profdata", self.llvm, "merge", "-o", str(profile), "--compiler", CLANGXX, str(raw)]
        )
        self.assertEqual(code, 0, stderr)
        stamp_path = Path(str(profile) + ".json")
        stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
        stamp["compiler"]["version_line"] = "clang version 22.1.0 (recorded on another toolchain)"
        stamp["compiler"]["base_version"] = "22.1"
        stamp_path.write_text(json.dumps(stamp), encoding="utf-8")
        out_dir = self.dir / "out_compiler"
        args = [
            "--llvm-profdata",
            self.llvm,
            "prepare",
            str(profile),
            "--out-dir",
            str(out_dir),
            "--clangxx",
            CLANGXX,
        ]
        code, _stdout, stderr = run_cli(args)
        self.assertEqual(code, 1)
        self.assertIn("compiler version mismatch", stderr)
        code, _stdout, stderr = run_cli([*args, "--allow-compiler-mismatch"])
        self.assertEqual(code, 0, stderr)
        self.assertTrue(any(out_dir.glob("profile-*.profdata")))

    def test_check_log_reports_and_enforces_threshold(self):
        profile = self.dir / "log.profdata"
        # Four functions: the denominator is the profile's Total functions count.
        profile_functions = [("f0", 1, [1]), ("f1", 2, [1]), ("f2", 3, [1]), ("f3", 4, [1])]
        raw = self.make_raw("log", profile_functions)
        code, _stdout, stderr = run_cli(["--llvm-profdata", self.llvm, "merge", "-o", str(profile), str(raw)])
        self.assertEqual(code, 0, stderr)
        log = self.dir / "build.log"
        log.write_text(
            "\n".join(
                [
                    "[1/8] Building CXX object gpu/shim/a.cpp.obj",
                    r"warning: D:\work\gow3_pc\gpu\shim\a.cpp: function control flow change detected (hash mismatch) old_func Hash = 1 up to 1 count discarded [-Wbackend-plugin]",
                    "warning: /home/u/wt/gow3_pc/src/b.c: no profile data available for function new_func Hash = 2 up to 0 count discarded [-Wbackend-plugin]",
                    "[2/8] Linking CXX executable gow3-probe.exe",
                ]
            )
            + "\n",
            encoding="utf-8",
        )
        code, stdout, stderr = run_cli(
            ["--llvm-profdata", self.llvm, "check-log", "--log", str(log), "--profile", str(profile)]
        )
        self.assertEqual(code, 0, stderr)
        self.assertIn("1 functions changed and 1 are new since the profile, in the 2 steps built now (50.0% of the 4 profiled)", stdout)
        self.assertIn("  1 gpu/shim/a.cpp", stdout)
        self.assertIn("  1 src/b.c", stdout)
        code, _stdout, stderr = run_cli(
            [
                "--llvm-profdata",
                self.llvm,
                "check-log",
                "--log",
                str(log),
                "--profile",
                str(profile),
                "--max-unmatched",
                "49.9",
            ]
        )
        self.assertEqual(code, 3)
        self.assertIn("more than the 49.9% allowed", stderr)
        code, _stdout, stderr = run_cli(
            [
                "--llvm-profdata",
                self.llvm,
                "check-log",
                "--log",
                str(log),
                "--profile",
                str(profile),
                "--max-unmatched",
                "50",
            ]
        )
        self.assertEqual(code, 0, stderr)
        clean_log = self.dir / "clean.log"
        clean_log.write_text("[1/8] Building CXX object a.obj\n[2/8] Building CXX object b.obj\n", encoding="utf-8")
        code, stdout, stderr = run_cli(
            ["--llvm-profdata", self.llvm, "check-log", "--log", str(clean_log), "--profile", str(profile)]
        )
        self.assertEqual(code, 0, stderr)
        self.assertIn("0 functions changed and 0 are new since the profile, in the 2 steps built now (0.0% of the 4 profiled)", stdout)


if __name__ == "__main__":
    unittest.main()
