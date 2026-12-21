"""GitHub #414: water ripple simulation time step above 60 FPS (probe_uncharted.py patches)."""
import contextlib
import io
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import probe_uncharted as probe  # noqa: E402

EXECUTABLES = ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf")


def pattern_bytes(pattern):
    text = pattern.replace(" ", "")
    assert "??" not in text
    return bytes.fromhex(text)


def edits_of(variant):
    if len(variant) == 2:
        return variant[1]
    _, offset, original, replacement = variant
    return [(offset, original, replacement)]


class WaterRipplePatchTests(unittest.TestCase):
    def setUp(self):
        self._patches = []
        for executable in EXECUTABLES:
            description, variants = probe.WATER_RIPPLE_DT_PATCHES[executable][0]
            variant = variants[0]
            pattern = pattern_bytes(variant[0])
            edits = edits_of(variant)
            base = 0x10000
            end = base + max(offset + len(original) for offset, original, _ in edits)
            image = bytearray(b"\xcc" * (end + 0x40))
            image[base:base + len(pattern)] = pattern
            # A stub's cave is outside the matched code and must be zero padding.
            for offset, original, _ in edits:
                at = base + offset
                if image[at:at + len(original)] == original:
                    continue
                if original == bytes(len(original)) and offset >= len(pattern):
                    image[at:at + len(original)] = original
                    continue
                raise AssertionError(f"{executable}: edit at {offset:#x} does not match the pattern")
            self._patches.append((executable, description, variant, base, bytes(image)))

    def test_one_102_variant_per_game_with_specific_replacement(self):
        self.assertEqual(set(probe.WATER_RIPPLE_DT_PATCHES), set(EXECUTABLES))
        replacements = {}
        for executable, description, variant, base, image in self._patches:
            self.assertEqual(len(edit := edits_of(variant)), 1 if executable != "eboot.bin" else 2)
            for _, original, replacement in edit:
                self.assertEqual(len(original), len(replacement))
            replacements[executable] = edit[0][2] if executable == "eboot.bin" else edit[0][2]
        # U2/U3: the fixed 1/60 store becomes a min with the same constant.
        self.assertEqual(replacements["big2-ps4_Shipping.elf"], bytes.fromhex("c5da5d25e9021800"))
        self.assertEqual(replacements["big3-ps4_Shipping.elf"], bytes.fromhex("c5da5d2585cf5000"))

    def test_apply_patches_changes_only_the_three_sites(self):
        for executable, description, variant, base, image in self._patches:
            with tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / executable
                path.write_bytes(image)
                output = io.StringIO()
                with contextlib.redirect_stdout(output):
                    probe.apply_patches(path, [(description, [variant])])
                result = path.read_bytes()
                self.assertIn("Patched:", output.getvalue())
                self.assertNotIn("NOT applied", output.getvalue())
                expected = bytearray(image)
                for offset, _, replacement in edits_of(variant):
                    expected[base + offset:base + offset + len(replacement)] = replacement
                self.assertEqual(result, bytes(expected), executable)

    def test_u1_stub_clamps_real_dt_and_returns_to_the_override_exit(self):
        executable, _, variant, base, image = self._patches[0]
        self.assertEqual(executable, "eboot.bin")
        edits = edits_of(variant)
        site_offset, _, jump = edits[0]
        cave_offset, _, stub = edits[1]
        # Pattern start is 0x5d4968; cave is 0x920180 and the branch lands at 0x5d49b3.
        self.assertEqual(site_offset, 0x5d49a6 - 0x5d4968)
        self.assertEqual(cave_offset, 0x920180 - 0x5d4968)
        self.assertEqual(jump[:1], b"\xe9")
        self.assertEqual(jump[5:], b"\x90" * 3)
        site = base + site_offset
        cave = base + cave_offset
        self.assertEqual(site + 5 + struct.unpack_from("<i", jump, 1)[0], cave)
        self.assertEqual(stub[:5], bytes.fromhex("c5fa1045c4"))       # vmovss xmm0, [rbp-0x3c]
        self.assertEqual(stub[5:9], bytes.fromhex("c5fa5d05"))        # vminss xmm0, xmm0, [rip+d]
        minss_end = cave + 5 + 8
        constant = base + (0x804c98 - 0x5d4968)
        self.assertEqual(minss_end + struct.unpack_from("<i", stub, 9)[0], constant)
        self.assertEqual(stub[13:18], bytes.fromhex("c5fa1145c4"))    # vmovss [rbp-0x3c], xmm0
        self.assertEqual(stub[18:19], b"\xe9")
        return_target = base + (0x5d49b3 - 0x5d4968)
        self.assertEqual(cave + 23 + struct.unpack_from("<i", stub, 19)[0], return_target)

    def test_unknown_version_and_changed_cave_bytes_are_left_untouched(self):
        description, variants = probe.WATER_RIPPLE_DT_PATCHES["big2-ps4_Shipping.elf"][0]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "unknown.elf"
            path.write_bytes(b"\x90" * 0x200)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                probe.apply_patches(path, [(description, variants)])
            self.assertIn("NOT applied", output.getvalue())
            self.assertEqual(path.read_bytes(), b"\x90" * 0x200)

        _, _, variant, base, image = self._patches[0]
        corrupted = bytearray(image)
        cave_offset = edits_of(variant)[1][0]
        corrupted[base + cave_offset] = 1
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "corrupt.elf"
            path.write_bytes(corrupted)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                probe.apply_patches(path, [(description, [variant])])
            # U1's cave edit fails its byte check, so even the jump is not written.
            self.assertIn("NOT applied", output.getvalue())
            self.assertEqual(path.read_bytes(), bytes(corrupted))

    def test_opt_out_environment_disables_each_games_patch(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            for executable in EXECUTABLES:
                self.assertEqual(probe.water_ripple_dt_patches(executable),
                                 probe.WATER_RIPPLE_DT_PATCHES[executable])
        with mock.patch.dict(os.environ, {"UNCHARTED_WATER_RIPPLE_DT": "0"}, clear=True):
            for executable in EXECUTABLES:
                self.assertEqual(probe.water_ripple_dt_patches(executable), [])
        self.assertEqual(probe.water_ripple_dt_patches("unknown"), [])


if __name__ == "__main__":
    unittest.main()
