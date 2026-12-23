"""GitHub #456: skip a non-finite Drake's Fortune sun-shadow ortho camera update."""
import contextlib
import io
import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import probe_uncharted as probe  # noqa: E402


class U1ShadowOrthoGuardTests(unittest.TestCase):
    def setUp(self):
        description, variants = probe.u1_shadow_ortho_guard_patch()
        self.description = description
        self.assertEqual(len(variants), 1)
        self.variant = variants[0]
        pattern_text, edits = self.variant
        self.pattern = bytes.fromhex(pattern_text.replace(" ", ""))
        self.edits = edits
        self.base = 0x10000
        end = self.base + max(offset + len(replacement)
                              for offset, _, replacement in edits)
        end = max(end, self.base + (0x911800 - probe.U1_SHADOW_ORTHO_BASE) + 32)
        self.image = bytearray(end + 0x40)
        self.image[self.base:self.base + len(self.pattern)] = self.pattern
        for offset, original, _ in edits:
            at = self.base + offset
            if at < self.base + len(self.pattern) and \
                    self.image[at:at + len(original)] == original:
                continue
            self.assertEqual(original, bytes(len(original)))  # zero padding
            self.assertEqual(self.image[at:at + len(original)], original)

    def test_patch_has_call_and_zero_padding_stub_only(self):
        call_offset, call_original, call_replacement = self.edits[0]
        cave_offset, cave_original, stub = self.edits[1]
        self.assertEqual(len(self.edits), 2)
        self.assertEqual(call_offset, 0x5a793e - 0x5a7937)
        self.assertEqual(call_original, bytes.fromhex("e85d1b0600"))
        self.assertEqual(cave_offset, probe.U1_SHADOW_ORTHO_CAVE - probe.U1_SHADOW_ORTHO_BASE)
        self.assertEqual(cave_original, bytes(probe.U1_SHADOW_ORTHO_STUB_SIZE))
        self.assertEqual(len(stub), probe.U1_SHADOW_ORTHO_STUB_SIZE)
        # Unsigned call -> the new stub; stub tail-jump -> the original ortho builder.
        self.assertEqual(call_replacement[:1], b"\xe8")
        site = 0x5a793e
        cave = probe.U1_SHADOW_ORTHO_CAVE
        self.assertEqual(site + 5 + struct.unpack_from("<i", call_replacement, 1)[0], cave)
        self.assertEqual(stub[0xb9], 0xe9)
        self.assertEqual(cave + 0xbe + struct.unpack_from("<i", stub, 0xba)[0], 0x6094a0)

    def test_stub_sanitizes_non_finite_matrices_and_skips_non_finite_camera(self):
        stub = self.edits[1][2]
        self.assertEqual(stub[0:0x0d], bytes.fromhex("4c8d9500fcffff41bb20000000"))
        self.assertEqual(stub[0x0d:0x1c], bytes.fromhex("418b02250000807f3d0000807f740b"))
        self.assertEqual(stub[0x1c:0x27], bytes.fromhex("4983c20441ffcb75e8eb49"))
        # Bad matrices are replaced in place with two identities at rbp-0x400..rbp-0x380.
        self.assertEqual(stub[0x27:0x3a], bytes.fromhex("4c8d9500fcffff4c8d1d8b000000b802000000"))
        self.assertEqual(stub[0x3a:0x3f], bytes.fromhex("c4c1781023"))   # load identity row
        self.assertEqual(stub[0x3f:0x44], bytes.fromhex("c4c1781122"))   # store [r10]
        self.assertEqual(stub[0x68:0x70], bytes.fromhex("4983c240ffc875ca"))
        self.assertEqual(stub[0xb9:0xbe], bytes.fromhex("e9e27dcfff"))
        self.assertEqual(stub[0xbe:0xc0], bytes.fromhex("c390"))
        identity = struct.pack("<16f", 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)
        self.assertEqual(stub[0xc0:0x100], identity)
        # Camera scalar fields and matrix rows: a non-finite camera skips the update.
        self.assertEqual(stub[0x70:0x76], bytes.fromhex("8b86b8000000"))
        self.assertEqual(stub[0x82:0x88], bytes.fromhex("8b86c8000000"))
        self.assertEqual(stub[0x94:0x9b], bytes.fromhex("4c8d96d0000000"))
        self.assertEqual(stub[0x9b:0xa1], bytes.fromhex("41bb10000000"))
        self.assertEqual(stub[0x80:0x82], bytes.fromhex("743c"))  # je skip for +b8
        self.assertEqual(stub[0xae:0xb0], bytes.fromhex("740e"))  # je skip for projection dword

    def test_apply_patches_changes_only_the_call_and_cave(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "eboot.bin"
            path.write_bytes(self.image)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                probe.apply_patches(path, [(self.description, [self.variant])])
            result = path.read_bytes()
            self.assertIn("Patched:", output.getvalue())
            self.assertNotIn("NOT applied", output.getvalue())
            expected = bytearray(self.image)
            for offset, _, replacement in self.edits:
                expected[self.base + offset:self.base + offset + len(replacement)] = replacement
            self.assertEqual(result, bytes(expected))

    def test_changed_cave_or_missing_pattern_does_not_modify_the_image(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "corrupt.bin"
            corrupted = bytearray(self.image)
            corrupted[self.base + self.edits[1][0]] = 1
            path.write_bytes(corrupted)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                probe.apply_patches(path, [(self.description, [self.variant])])
            self.assertIn("NOT applied", output.getvalue())
            self.assertEqual(path.read_bytes(), bytes(corrupted))

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "other.bin"
            path.write_bytes(b"\x90" * 0x200)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                probe.apply_patches(path, [(self.description, [self.variant])])
            self.assertIn("NOT applied", output.getvalue())
            self.assertEqual(path.read_bytes(), b"\x90" * 0x200)

    def test_test_knob_chains_through_guard_or_original_builder(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "guarded.bin"
            path.write_bytes(self.image)
            with contextlib.redirect_stdout(io.StringIO()):
                probe.apply_patches(path, [(self.description, [self.variant])])
            guarded = path.read_bytes()
            injector = 0x911800
            for guarded_on in (True, False):
                with self.subTest(guarded=guarded_on):
                    if not guarded_on:
                        # Rebuild the unguarded original so the test knob sees the original call.
                        path.write_bytes(self.image)
                    else:
                        path.write_bytes(guarded)
                    description, variants = probe.u1_shadow_ortho_test_patch(guarded_on)
                    output = io.StringIO()
                    with contextlib.redirect_stdout(output):
                        probe.apply_patches(path, [(description, variants)])
                    self.assertIn("Patched:", output.getvalue())
                    result = path.read_bytes()
                    # The call now reaches the NaN injector, whose tail jump reaches the guard
                    # when it is installed and the original builder otherwise.
                    call_at = self.base + 7
                    self.assertEqual(call_at + 5 + struct.unpack_from("<i", result, call_at + 1)[0],
                                     self.base + (injector - probe.U1_SHADOW_ORTHO_BASE))
                    stub_at = self.base + (injector - probe.U1_SHADOW_ORTHO_BASE)
                    self.assertEqual(result[stub_at:stub_at + 30],
                                     bytes.fromhex("4c8d9500fcffffb80000c07f41bb10000000"
                                                   "4189024983c20441ffcb75f4"))
                    self.assertEqual(result[stub_at + 30], 0xe9)
                    target = probe.U1_SHADOW_ORTHO_CAVE if guarded_on else 0x6094a0
                    self.assertEqual(stub_at + 35 + struct.unpack_from("<i", result, stub_at + 31)[0],
                                     self.base + (target - probe.U1_SHADOW_ORTHO_BASE))


if __name__ == "__main__":
    unittest.main()
