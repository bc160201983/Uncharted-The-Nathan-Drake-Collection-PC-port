"""Tests for the per-game menu.pak title logo decoder (launcher/game_logos.py)."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
import game_logos  # noqa: E402

try:
    from PIL import Image
except ImportError:
    Image = None


@unittest.skipIf(Image is None, "Pillow is needed for the logo decoder")
class LogoDecoderTests(unittest.TestCase):
    def test_logo_slot_names_follow_each_game_data_folder(self):
        slots = {"logo2.tga/ABC.ndb": 0, "logo2-alpha.tga/DEF.ndb": 0,
                 "logo2-jpn.tga/111.ndb": 0}
        self.assertEqual(game_logos._logo_slots(slots, "u2"), ("logo2.tga", "logo2-alpha.tga"))
        slots = {"logo.tga/ABC.ndb": 0, "logo-alpha.tga/DEF.ndb": 0}
        self.assertEqual(game_logos._logo_slots(slots, "u1"), ("logo.tga", "logo-alpha.tga"))
        slots = {"logo3.tga/ABC.ndb": 0, "logo3-alpha.tga/DEF.ndb": 0}
        self.assertEqual(game_logos._logo_slots(slots, "u3"), ("logo3.tga", "logo3-alpha.tga"))
        self.assertIsNone(game_logos._logo_slots({"other.tga/ABC.ndb": 0}, "u2"))

    def test_decodes_tiled_bc1_colour_and_bc4_alpha(self):
        # 4x4 block: BC1 red (c0=0xF800 > c1=0, all indices 0), BC4 alpha 200 (a0=200 > a1=0).
        colour = struct.pack("<HHI", 0xF800, 0x0000, 0)
        alpha = bytes((200, 0)) + bytes(6)
        image = game_logos._decode_logo(colour, alpha, 4, 4)
        self.assertEqual(image.mode, "RGBA")
        self.assertEqual(image.size, (4, 4))
        for x, y in ((0, 0), (3, 0), (0, 3), (3, 3), (1, 2)):
            self.assertEqual(image.getpixel((x, y)), (255, 0, 0, 200))

    def test_bc4_six_alpha_mode_and_bc1_three_colour_mode(self):
        # c0=0 (black) <= c1=0x001F (blue): index 1 is blue; alpha a0=10 <= a1=200, index 1 = a1.
        colour = struct.pack("<HHI", 0x0000, 0x001F, 0x55555555)
        alpha_bits = sum(1 << (3 * i) for i in range(16))
        alpha = bytes((10, 200)) + alpha_bits.to_bytes(6, "little")
        image = game_logos._decode_logo(colour, alpha, 4, 4)
        for x, y in ((0, 0), (3, 0), (0, 3), (3, 3), (1, 2)):
            self.assertEqual(image.getpixel((x, y)), (0, 0, 255, 200))

    def test_missing_game_data_returns_none(self):
        self.assertIsNone(game_logos.game_logo(ROOT / "does-not-exist", "u2"))
        self.assertIsNone(game_logos.game_logo(ROOT, "u9"))

    def test_each_game_uses_its_own_pak_folder(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for relative in ("u1data/build/main/pak19/ps4/menu.pak",
                             "u2data/build/main/pak22/ps4/menu.pak",
                             "u3data/build/main/pak23/ps4/menu.pak"):
                path = root / relative
                path.parent.mkdir(parents=True)
                path.write_bytes(b"fake")
            sentinel = object()
            with mock.patch.object(game_logos, "_load_cached", return_value=sentinel) as load:
                for key, pak in (("u1", "pak19"), ("u2", "pak22"), ("u3", "pak23")):
                    self.assertIs(game_logos.game_logo(root, key), sentinel)
                    called = load.call_args.args[0]
                    self.assertIn(f"{key}data", called)
                    self.assertIn(pak, called)


if __name__ == "__main__":
    unittest.main()
