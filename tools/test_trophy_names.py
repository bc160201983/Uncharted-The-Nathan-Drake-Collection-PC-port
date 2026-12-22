"""Tests for tools/trophy_names.py and the probe hook that feeds GOW3_TROPHY_NAMES.

Every fixture is synthetic (fake NP communication ids and fake trophy texts), made in a temporary
folder: no game files or real trophy names are needed. Adapted from Supermedo/uncharted_pc
tests/test_trophies.py (GPL-2.0-or-later) for this port's cache format and probe hook.
"""
import os
import struct
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import probe_uncharted as probe  # noqa: E402
import trophy_names  # noqa: E402

TROPHIES = [
    {'id': 0, 'grade': 'P', 'hidden': False, 'name': 'Platinum', 'detail': 'All of them'},
    {'id': 1, 'grade': 'B', 'hidden': False, 'name': 'First', 'detail': 'Do the first thing'},
    {'id': 2, 'grade': 'G', 'hidden': True, 'name': 'Secret', 'detail': 'Do\ta\nthing'},
]


def conf_xml(npcommid, trophies=TROPHIES):
    nodes = ''.join(
        f'<trophy id="{t["id"]:03d}" hidden="{"yes" if t["hidden"] else "no"}" ttype="{t["grade"]}" pid="-1"/>'
        for t in trophies)
    return f'<trophyconf version="1.1"><npcommid>{npcommid}</npcommid><group id="001"/>{nodes}</trophyconf>'


def texts_xml(npcommid, title='Fixture Game\u2122', trophies=TROPHIES):
    nodes = ''.join(
        f'<trophy id="{t["id"]:03d}" ttype="{t["grade"]}"><name>{t["name"]}</name>'
        f'<detail>{t["detail"]}</detail></trophy>'
        for t in trophies)
    return (f'<trophyconf><npcommid>{npcommid}</npcommid><title-name>{title}</title-name>'
            f'<title-detail>A game</title-detail><group id="001"><name>G</name></group>{nodes}</trophyconf>')


def cbc_encrypt(aes, data, iv):
    out, previous = [], iv
    for i in range(0, len(data), 16):
        block = bytes(a ^ b for a, b in zip(data[i:i + 16], previous))
        previous = aes.encrypt_block(block)
        out.append(previous)
    return b''.join(out)


def esfm(npcommid, xml):
    """An encrypted trophy text entry as a trophy pack holds it: the first cipher block doubles
    as the IV of the rest (plain: a zero block, then the XML)."""
    aes = trophy_names.title_key(npcommid)
    body = bytes(16) + xml.encode('utf-8')
    body += bytes(-len(body) % 16)
    return cbc_encrypt(aes, body, bytes(16))


def make_trp(entries):
    """entries: [(name, flag, bytes)] -> bytes of a trophy pack."""
    table, data = b'', b''
    offset = 0x60 + 64 * len(entries)
    for name, flag, blob in entries:
        table += name.encode().ljust(32, b'\0') + struct.pack('>QQI', offset + len(data), len(blob), flag) + bytes(12)
        data += blob
    header = struct.pack('>IIQIII', trophy_names.TRP_MAGIC, 3, 0x60 + len(table) + len(data), len(entries), 64, 0)
    return header.ljust(0x60, b'\0') + table + data


PNG = b'\x89PNG\r\n\x1a\nnot really a picture'


def fixture(folder, list_no=1, npcommid='NPWR09798_00', npbind=False, title='Fixture Game\u2122'):
    game = Path(folder)
    sys_dir = game / 'sce_sys'
    (sys_dir / 'trophy').mkdir(parents=True, exist_ok=True)
    entries = [('TROPCONF.ESFM', 3, esfm(npcommid, conf_xml(npcommid))),
               ('TROP.ESFM', 3, esfm(npcommid, texts_xml(npcommid, title))),
               ('TROP_01.ESFM', 3, esfm(npcommid, texts_xml(npcommid, title, [
                   dict(t, name='Erster' if t['name'] == 'First' else t['name']) for t in TROPHIES]))),
               ('TROP001.PNG', 0, PNG), ('ICON0.PNG', 0, PNG), ('GR001.PNG', 0, PNG)]
    filename = trophy_names.SETS[list_no][0]
    (sys_dir / 'trophy' / filename).write_bytes(make_trp(entries))
    if npbind:
        (sys_dir / 'npbind.dat').write_bytes(b'\0' * 7 + npcommid.encode() + b'\0' * 9)
    return game / 'sce_sys' / 'trophy' / filename


class AesTests(unittest.TestCase):
    def test_fips_197_vector(self):
        aes = trophy_names.AES128(bytes(range(16)))
        plain = bytes.fromhex('00112233445566778899aabbccddeeff')
        cipher = bytes.fromhex('69c4e0d86a7b0430d8cdb78070b4c55a')
        self.assertEqual(aes.encrypt_block(plain), cipher)
        self.assertEqual(aes.decrypt_block(cipher), plain)

    def test_cbc_round_trip(self):
        aes = trophy_names.AES128(b'0123456789abcdef')
        data = bytes(range(64))
        self.assertEqual(aes.cbc_decrypt(cbc_encrypt(aes, data, b'i' * 16), b'i' * 16), data)


class PackTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.game = self.root / 'game'

    def test_load_with_known_id(self):
        pack = fixture(self.game)
        info = trophy_names.load_trp(pack, self.game, 8)
        self.assertEqual(info['npcommid'], 'NPWR09798_00')
        self.assertEqual(info['title'], 'Fixture Game\u2122')
        self.assertEqual(info['detail'], 'A game')
        self.assertEqual(sorted(info['trophies']), [0, 1, 2])
        self.assertEqual(info['trophies'][0]['grade'], 'P')
        self.assertTrue(info['trophies'][2]['hidden'])
        self.assertEqual(info['trophies'][1]['name'], 'First')
        self.assertEqual(info['trophies'][2]['detail'], 'Do\ta\nthing')
        self.assertEqual(info['groups'], 1)

    def test_language_text_and_default_fallback(self):
        pack = fixture(self.game)
        self.assertEqual(trophy_names.load_trp(pack, self.game, 1)['trophies'][1]['name'], 'Erster')
        self.assertEqual(trophy_names.load_trp(pack, self.game, 8)['trophies'][1]['name'], 'First')

    def test_id_from_npbind_and_by_search(self):
        pack = fixture(self.game, npcommid='NPWR00123_00', npbind=True)
        self.assertEqual(trophy_names.load_trp(pack, self.game, 1)['npcommid'], 'NPWR00123_00')
        (self.game / 'sce_sys' / 'npbind.dat').unlink()
        self.assertEqual(trophy_names.load_trp(pack, self.game, 1)['npcommid'], 'NPWR00123_00')

    def test_not_a_pack_and_truncated(self):
        broken = self.root / 'broken.trp'
        broken.write_bytes(b'nope' * 100)
        with self.assertRaises(trophy_names.TrophyError):
            trophy_names.read_trp(broken)
        pack = fixture(self.game)
        data = pack.read_bytes()
        pack.write_bytes(data[:0x70])
        with self.assertRaises(trophy_names.TrophyError):
            trophy_names.read_trp(pack)

    def test_corrupt_text_falls_back_to_default_language(self):
        pack = fixture(self.game)
        data = bytearray(pack.read_bytes())
        # Find TROP_01.ESFM's data offset through the index and damage its cipher text.
        count, entry_size = struct.unpack('>II', data[16:24])
        for i in range(count):
            at = 0x60 + i * entry_size
            if data[at:at + 32].split(b'\0', 1)[0] == b'TROP_01.ESFM':
                offset, size = struct.unpack('>QQ', data[at + 32:at + 48])
                data[offset:offset + size] = bytes(size)
                break
        else:
            self.fail('TROP_01.ESFM not in the fixture index')
        pack.write_bytes(data)
        info = trophy_names.load_trp(pack, self.game, 1)
        self.assertEqual(info['trophies'][1]['name'], 'First')  # TROP.ESFM instead

    def test_cache_round_trip_and_reuse(self):
        fixture(self.game)
        out = self.root / 'user' / 'trophy'
        cache = trophy_names.prepare(self.game, out, 8)
        self.assertEqual(cache, out / 'names.txt')
        info = trophy_names.read_cache(cache)
        self.assertEqual(info['sets'][1]['npcommid'], 'NPWR09798_00')
        self.assertEqual(info['sets'][1]['trophies'][2],
                         {'grade': 'G', 'hidden': True, 'name': 'Secret', 'detail': 'Do\ta\nthing'})
        stamp = cache.stat().st_mtime_ns
        trophy_names.prepare(self.game, out, 8)
        self.assertEqual(cache.stat().st_mtime_ns, stamp)  # same pack and language: reused
        trophy_names.prepare(self.game, out, 1)
        self.assertEqual(trophy_names.read_cache(cache)['sets'][1]['trophies'][1]['name'], 'Erster')

    def test_three_packs_in_one_cache(self):
        fixture(self.game, 1, 'NPWR09798_00')
        fixture(self.game, 2, 'NPWR09799_00')
        fixture(self.game, 3, 'NPWR09801_00')
        out = self.root / 'trophy'
        cache = trophy_names.prepare(self.game, out, 1)
        info = trophy_names.read_cache(cache)
        self.assertEqual(sorted(info['sets']), [1, 2, 3])
        for list_no, (filename, npcommid) in trophy_names.SETS.items():
            self.assertEqual(info['sets'][list_no]['npcommid'], npcommid)
            self.assertEqual(info['sets'][list_no]['trophies'][1]['name'], 'Erster')

    def test_corrupt_pack_is_skipped_others_kept(self):
        fixture(self.game, 1, 'NPWR09798_00')
        fixture(self.game, 2, 'NPWR09799_00')
        (self.game / 'sce_sys' / 'trophy' / 'trophy02.trp').write_bytes(b'not a pack')
        out = self.root / 'trophy'
        cache = trophy_names.prepare(self.game, out, 1)
        self.assertIsNotNone(cache)
        info = trophy_names.read_cache(cache)
        self.assertEqual(sorted(info['sets']), [1])

    def test_all_packs_corrupt_removes_stale_cache(self):
        pack = fixture(self.game)
        pack.write_bytes(b'not a pack')
        out = self.root / 'trophy'
        out.mkdir()
        (out / 'names.txt').write_text('stale', encoding='utf-8')
        self.assertIsNone(trophy_names.prepare(self.game, out))
        self.assertFalse((out / 'names.txt').exists())

    def test_game_without_packs_removes_stale_cache(self):
        out = self.root / 'trophy'
        out.mkdir()
        (out / 'names.txt').write_text('stale', encoding='utf-8')
        self.assertIsNone(trophy_names.prepare(self.root / 'missing-game', out))
        self.assertFalse((out / 'names.txt').exists())

    def test_cache_format_checks(self):
        out = self.root / 'trophy'
        out.mkdir()
        cache = out / 'names.txt'
        cache.write_text('other\t1\tstamp\n', encoding='utf-8')
        self.assertIsNone(trophy_names.read_cache(cache))
        cache.write_text('gow3-trophy-names\t99\tstamp\n', encoding='utf-8')
        self.assertIsNone(trophy_names.read_cache(cache))
        cache.write_text('gow3-trophy-names\t1\tstamp\nset\t1\tNPWR1\tt\td\n', encoding='utf-8')
        self.assertEqual(trophy_names.read_cache(cache)['sets'][1]['trophies'], {})

    def test_text_escapes(self):
        self.assertEqual(trophy_names.unescape(trophy_names.escape('a\tb\nc\\d')), 'a\tb\nc\\d')


class ProbeHookTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.game = self.root / 'game'
        self.user = self.root / 'user'

    def test_probe_points_runtime_at_user_cache(self):
        fixture(self.game, 1, 'NPWR09798_00', npbind=True)
        env = {}
        cache = probe.add_trophy_names(env, self.game, self.user)
        expected = self.user / 'trophy' / 'names.txt'
        self.assertEqual(cache, expected)
        self.assertEqual(env['GOW3_TROPHY_NAMES'], str(expected))
        info = trophy_names.read_cache(expected)
        self.assertEqual(info['sets'][1]['trophies'][1]['name'], 'Erster')

    def test_missing_packs_leave_env_untouched(self):
        env = {}
        self.assertIsNone(probe.add_trophy_names(env, self.root / 'no-game', self.user))
        self.assertNotIn('GOW3_TROPHY_NAMES', env)
        self.assertFalse((self.user / 'trophy' / 'names.txt').exists())

    def test_cache_is_prepared_even_when_names_start_hidden(self):
        # The runtime switch (GOW3_TROPHY_NAMES_SHOW / trophy_names) only hides the texts; the
        # probe still prepares the cache so turning them on live in the Trophies tab works.
        fixture(self.game, 1, 'NPWR09798_00', npbind=True)
        env = {}
        with mock.patch.dict(os.environ, {'GOW3_TROPHY_NAMES_SHOW': '0'}):
            cache = probe.add_trophy_names(env, self.game, self.user)
        self.assertEqual(cache, self.user / 'trophy' / 'names.txt')
        self.assertEqual(env['GOW3_TROPHY_NAMES'], str(cache))
        self.assertNotIn('GOW3_TROPHY_NAMES_SHOW', env)
        self.assertEqual(trophy_names.read_cache(cache)['sets'][1]['trophies'][1]['name'], 'Erster')


class Shadps4XmlExportTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.user = self.root / 'user'
        self.trophy_dir = self.user / 'trophy'
        self.trophy_dir.mkdir(parents=True)
        sets = {1: {'npcommid': 'NPWR00123_00', 'title': 'Test Collection', 'detail': 'Test detail',
                    'trophies': {
                        0: {'grade': 'P', 'hidden': False, 'name': 'Platinum', 'detail': 'All of them'},
                        1: {'grade': 'B', 'hidden': False, 'name': 'First', 'detail': 'Do the first thing'},
                        2: {'grade': 'G', 'hidden': True, 'name': 'Secret', 'detail': 'Hidden thing'},
                    }}}
        trophy_names.write_cache(sets, self.trophy_dir / 'names.txt', 'test-stamp')

    def test_exports_shadps4_compatible_progress_xml(self):
        (self.trophy_dir / 'trophy01.txt').write_text(
            '1 1700000000\n2 1800000000\nnot-a-number\n99 5\n', encoding='utf-8')
        files = trophy_names.export_shadps4_xml(self.user)
        self.assertEqual(files, [self.trophy_dir / 'NPWR00123_00.XML'])
        root = ET.parse(files[0]).getroot()
        self.assertEqual(root.tag, 'trophyconf')
        self.assertEqual(root.findtext('npcommid'), 'NPWR00123_00')
        self.assertEqual(root.findtext('title-name'), 'Test Collection')
        trophies = {int(node.get('id')): node for node in root.findall('trophy')}
        self.assertEqual(sorted(trophies), [0, 1, 2])
        self.assertIsNone(trophies[0].get('unlockstate'))
        self.assertIsNone(trophies[0].get('timestamp'))
        self.assertEqual(trophies[0].get('ttype'), 'P')
        self.assertEqual(trophies[1].get('unlockstate'), 'true')
        self.assertEqual(trophies[1].get('timestamp'), '1700000000')
        self.assertEqual(trophies[1].get('ttype'), 'B')
        self.assertEqual(trophies[1].findtext('name'), 'First')
        self.assertEqual(trophies[2].get('hidden'), 'yes')
        self.assertEqual(trophies[2].get('unlockstate'), 'true')
        self.assertEqual(trophies[2].get('timestamp'), '1800000000')
        # Exporting again without changes is idempotent and keeps the same file.
        before = files[0].stat().st_mtime_ns
        self.assertEqual(trophy_names.export_shadps4_xml(self.user), files)
        self.assertEqual(files[0].stat().st_mtime_ns, before)

    def test_exports_locked_list_before_first_unlock(self):
        files = trophy_names.export_shadps4_xml(self.user)
        self.assertEqual(len(files), 1)
        root = ET.parse(files[0]).getroot()
        self.assertEqual(len(root.findall('trophy')), 3)
        self.assertTrue(all(node.get('unlockstate') is None for node in root.findall('trophy')))

    def test_missing_cache_writes_nothing(self):
        (self.trophy_dir / 'names.txt').unlink()
        self.assertEqual(trophy_names.export_shadps4_xml(self.user), [])
        self.assertEqual(list(self.trophy_dir.glob('NPWR*.XML')), [])

    def test_probe_export_hook_writes_files(self):
        (self.trophy_dir / 'trophy01.txt').write_text('1 1700000000\n', encoding='utf-8')
        files = probe.export_trophy_xml(self.user)
        self.assertEqual(files, [self.trophy_dir / 'NPWR00123_00.XML'])
        self.assertIn('unlockstate="true"', files[0].read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main()
