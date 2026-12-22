"""Tests for importing speech PSARC packs from another Uncharted dump (#437)."""
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
import voice_packs  # noqa: E402


class VoicePackTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.target = self.root / "target"
        (self.target / "sce_sys").mkdir(parents=True)
        (self.target / "eboot.bin").write_bytes(b"fake")
        (self.target / "sce_sys" / "param.sfo").write_bytes(b"fake")
        self.source = self.root / "source"
        self.files = {
            "u1data/build/main/sound1/speech/french_ps4.psarc": b"u1-french",
            "u2data/build/main/sound1/speech/french_ps4.psarc": b"u2-french",
            "u2data/build/main/sound1/speech/english_ps4.psarc": b"u2-english",
            "u3data/build/main/sound1/streams/speech/french_ps4.psarc": b"u3-french",
            "u2data/build/main/sound1/speech/notes.txt": b"not a pack",
        }
        for relative, data in self.files.items():
            path = self.source / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

    def test_finds_only_speech_psarc_at_the_game_paths(self):
        found = voice_packs.find_speech_packs(self.source)
        self.assertEqual(set(found), {Path(p) for p in self.files if p.endswith(".psarc")})
        self.assertNotIn(Path("u2data/build/main/sound1/speech/notes.txt"), found)
        french = voice_packs.find_speech_packs(self.source, "french")
        self.assertEqual(len(french), 3)
        self.assertTrue(all(path.name == "french_ps4.psarc" for path in french.values()))

    def test_import_copies_missing_packs_without_touching_existing(self):
        existing = self.target / "u2data/build/main/sound1/speech/french_ps4.psarc"
        existing.parent.mkdir(parents=True)
        existing.write_bytes(b"existing")
        result = voice_packs.import_packs(self.source, self.target)
        self.assertEqual(set(result["copied"]), {
            "u1data/build/main/sound1/speech/french_ps4.psarc",
            "u2data/build/main/sound1/speech/english_ps4.psarc",
            "u3data/build/main/sound1/streams/speech/french_ps4.psarc",
        })
        self.assertEqual(result["skipped"], ["u2data/build/main/sound1/speech/french_ps4.psarc"])
        self.assertEqual(existing.read_bytes(), b"existing")
        for relative in result["copied"]:
            self.assertEqual((self.target / relative).read_bytes(), self.files[relative])
        self.assertFalse((self.target / "u2data/build/main/sound1/speech/notes.txt").exists())

    def test_language_filter_and_replace(self):
        result = voice_packs.import_packs(self.source, self.target, language="french", dry_run=True)
        self.assertEqual(result["copied"], [])
        self.assertEqual(len(result["to_copy"]), 3)
        self.assertFalse((self.target / "u1data").exists())
        result = voice_packs.import_packs(self.source, self.target, language="french")
        self.assertEqual(len(result["copied"]), 3)
        self.assertFalse((self.target / "u2data/build/main/sound1/speech/english_ps4.psarc").exists())
        changed = self.source / "u2data/build/main/sound1/speech/french_ps4.psarc"
        changed.write_bytes(b"newer-french")
        result = voice_packs.import_packs(self.source, self.target, language="french", replace=True)
        self.assertEqual(len(result["copied"]), 3)
        self.assertEqual((self.target / "u2data/build/main/sound1/speech/french_ps4.psarc").read_bytes(),
                         b"newer-french")

    def test_invalid_target_and_missing_source_are_reported(self):
        with self.assertRaises(ValueError):
            voice_packs.import_packs(self.source, self.root / "not-a-game")
        empty = self.root / "empty"
        empty.mkdir()
        with self.assertRaises(ValueError):
            voice_packs.import_packs(empty, self.target)

    def test_failed_copy_leaves_no_partial_pack(self):
        relative = "u1data/build/main/sound1/speech/french_ps4.psarc"
        destination = self.target / relative
        destination.parent.mkdir(parents=True)
        destination.write_bytes(b"old")

        def fail(src, dst):
            Path(dst).write_bytes(b"partial")
            raise OSError("disk full")

        with mock.patch.object(voice_packs.shutil, "copyfile", side_effect=fail):
            with self.assertRaises(OSError):
                voice_packs.import_packs(self.source, self.target, replace=True)
        self.assertEqual(destination.read_bytes(), b"old")
        self.assertFalse(destination.with_name(destination.name + ".importing").exists())

    def test_launcher_has_the_import_button(self):
        source = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn('("Import language audio", self.import_voice_packs)', source)
        self.assertIn("voice_packs.import_packs(source, target, language=language_arg", source)

    def test_source_may_be_a_parent_of_cusa_folders(self):
        nested = self.root / "downloads" / "CUSA02343" / "uroot"
        source_pack = self.source / "u2data/build/main/sound1/speech/french_ps4.psarc"
        destination = nested / "u2data/build/main/sound1/speech/french_ps4.psarc"
        destination.parent.mkdir(parents=True)
        destination.write_bytes(source_pack.read_bytes())
        found = voice_packs.find_speech_packs(self.root / "downloads", "french")
        self.assertEqual(list(found), [Path("u2data/build/main/sound1/speech/french_ps4.psarc")])


if __name__ == "__main__":
    unittest.main()
