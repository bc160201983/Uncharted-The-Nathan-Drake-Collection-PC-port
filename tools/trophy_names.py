#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Trophy names and descriptions for the Uncharted port, read from the player's own game files.

sce_sys/trophy/trophy01.trp (Drake's Fortune), trophy02.trp (Among Thieves) and trophy03.trp
(Drake's Deception) are PS4 trophy packs. Their texts (TROPCONF.ESFM and the language files
TROP_<lang>.ESFM, e.g. TROP_01.ESFM for English (United States)) are AES-128-CBC encrypted.
The key of a set comes from the console's trophy key (public; shadPS4 uses the same one) and the
set's NP communication id (NPWRxxxxx_00), read from sce_sys/npbind.dat or found by trying the
collection's ids / every NPWR number.

Adapted from Supermedo/uncharted_pc scripts/trophies.py (commit 4cca59d by drakolordx7,
GPL-2.0-or-later): https://github.com/Supermedo/uncharted_pc/commit/4cca59d
Only the AES/TRP/ESFM parser and the text cache are used here; unlocks and pictures stay in the
port's runtime (gow3_trophies.cpp / runtime_services.c). The launcher (tools/probe_uncharted.py)
runs prepare() before a game starts and passes the cache to the runtime as GOW3_TROPHY_NAMES.
No trophy names are stored in this repository: every text comes from the player's game copy.

    python trophy_names.py <game folder> --out <user>/trophy [--lang 1]
"""
import argparse
import os
import re
import struct
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

# The console's trophy key (public: PS4 tools and shadPS4 use the same one).
TROPHY_KEY = bytes.fromhex('21F41A6BAD8A1D3ECA7AD586C101B7A9')
# The collection's three trophy packs and their NP communication ids. These are identifiers only;
# the id is looked for in npbind.dat first, then here, then by trying every NPWR number.
SETS = {1: ('trophy01.trp', 'NPWR09798_00'),
        2: ('trophy02.trp', 'NPWR09799_00'),
        3: ('trophy03.trp', 'NPWR09801_00')}
TRP_MAGIC = 0xDCA24D00
CACHE_FORMAT = 1
CACHE_NAME = 'names.txt'
CACHE_HEADER = 'gow3-trophy-names'


# ---- AES-128 (table based; the key schedule and one block at a time is all this needs) ----------
# From Supermedo/uncharted_pc scripts/trophies.py (drakolordx7, GPL-2.0-or-later).

def _tables():
    sbox, p, q = [0] * 256, 1, 1
    while True:
        p = (p ^ ((p << 1) & 0xFF) ^ (0x1B if p & 0x80 else 0)) & 0xFF
        q ^= q << 1
        q ^= q << 2
        q ^= q << 4
        q &= 0xFF
        if q & 0x80:
            q ^= 0x09
        x = q
        for shift in (1, 2, 3, 4):
            x ^= ((q << shift) | (q >> (8 - shift))) & 0xFF
        sbox[p] = x ^ 0x63
        if p == 1:
            break
    sbox[0] = 0x63
    inverse = [0] * 256
    for i, value in enumerate(sbox):
        inverse[value] = i

    def mul(a, b):
        out = 0
        while b:
            if b & 1:
                out ^= a
            a = ((a << 1) ^ (0x11B if a & 0x80 else 0)) & 0x1FF
            b >>= 1
        return out

    def ror(word, bits):
        return ((word >> bits) | (word << (32 - bits))) & 0xFFFFFFFF
    te0 = [mul(s, 2) << 24 | s << 16 | s << 8 | mul(s, 3) for s in sbox]
    td0 = [mul(s, 14) << 24 | mul(s, 9) << 16 | mul(s, 13) << 8 | mul(s, 11) for s in map(inverse.__getitem__, range(256))]
    te = [te0] + [[ror(w, 8 * i) for w in te0] for i in (1, 2, 3)]
    td = [td0] + [[ror(w, 8 * i) for w in td0] for i in (1, 2, 3)]
    return sbox, inverse, te, td


SBOX, INV_SBOX, TE, TD = _tables()


def _expand(key):
    words = list(struct.unpack('>4I', key))
    rcon = 1
    for i in range(4, 44):
        w = words[i - 1]
        if i % 4 == 0:
            w = ((w << 8) | (w >> 24)) & 0xFFFFFFFF
            w = SBOX[w >> 24] << 24 | SBOX[(w >> 16) & 255] << 16 | SBOX[(w >> 8) & 255] << 8 | SBOX[w & 255]
            w ^= rcon << 24
            rcon = (rcon << 1) ^ (0x11B if rcon & 0x80 else 0)
        words.append(words[i - 4] ^ w)
    return words


class AES128:
    def __init__(self, key):
        self.enc = _expand(key)
        # Equivalent inverse cipher: round keys reversed, the middle ones through InvMixColumns.
        dec = []
        for r in range(10, -1, -1):
            dec += self.enc[4 * r:4 * r + 4]
        for i in range(4, 40):
            w = dec[i]
            dec[i] = (TD[0][SBOX[w >> 24]] ^ TD[1][SBOX[(w >> 16) & 255]] ^
                      TD[2][SBOX[(w >> 8) & 255]] ^ TD[3][SBOX[w & 255]])
        self.dec = dec

    def encrypt_block(self, block):
        k = self.enc
        s0, s1, s2, s3 = (w ^ k[i] for i, w in enumerate(struct.unpack('>4I', block)))
        t0, t1, t2, t3 = TE
        for r in range(1, 10):
            n = 4 * r
            s0, s1, s2, s3 = (
                t0[s0 >> 24] ^ t1[(s1 >> 16) & 255] ^ t2[(s2 >> 8) & 255] ^ t3[s3 & 255] ^ k[n],
                t0[s1 >> 24] ^ t1[(s2 >> 16) & 255] ^ t2[(s3 >> 8) & 255] ^ t3[s0 & 255] ^ k[n + 1],
                t0[s2 >> 24] ^ t1[(s3 >> 16) & 255] ^ t2[(s0 >> 8) & 255] ^ t3[s1 & 255] ^ k[n + 2],
                t0[s3 >> 24] ^ t1[(s0 >> 16) & 255] ^ t2[(s1 >> 8) & 255] ^ t3[s2 & 255] ^ k[n + 3])
        sb = SBOX
        return struct.pack('>4I',
                           (sb[s0 >> 24] << 24 | sb[(s1 >> 16) & 255] << 16 | sb[(s2 >> 8) & 255] << 8 | sb[s3 & 255]) ^ k[40],
                           (sb[s1 >> 24] << 24 | sb[(s2 >> 16) & 255] << 16 | sb[(s3 >> 8) & 255] << 8 | sb[s0 & 255]) ^ k[41],
                           (sb[s2 >> 24] << 24 | sb[(s3 >> 16) & 255] << 16 | sb[(s0 >> 8) & 255] << 8 | sb[s1 & 255]) ^ k[42],
                           (sb[s3 >> 24] << 24 | sb[(s0 >> 16) & 255] << 16 | sb[(s1 >> 8) & 255] << 8 | sb[s2 & 255]) ^ k[43])

    def decrypt_block(self, block):
        k = self.dec
        s0, s1, s2, s3 = (w ^ k[i] for i, w in enumerate(struct.unpack('>4I', block)))
        t0, t1, t2, t3 = TD
        for r in range(1, 10):
            n = 4 * r
            s0, s1, s2, s3 = (
                t0[s0 >> 24] ^ t1[(s3 >> 16) & 255] ^ t2[(s2 >> 8) & 255] ^ t3[s1 & 255] ^ k[n],
                t0[s1 >> 24] ^ t1[(s0 >> 16) & 255] ^ t2[(s3 >> 8) & 255] ^ t3[s2 & 255] ^ k[n + 1],
                t0[s2 >> 24] ^ t1[(s1 >> 16) & 255] ^ t2[(s0 >> 8) & 255] ^ t3[s3 & 255] ^ k[n + 2],
                t0[s3 >> 24] ^ t1[(s2 >> 16) & 255] ^ t2[(s1 >> 8) & 255] ^ t3[s0 & 255] ^ k[n + 3])
        ib = INV_SBOX
        return struct.pack('>4I',
                           (ib[s0 >> 24] << 24 | ib[(s3 >> 16) & 255] << 16 | ib[(s2 >> 8) & 255] << 8 | ib[s1 & 255]) ^ k[40],
                           (ib[s1 >> 24] << 24 | ib[(s0 >> 16) & 255] << 16 | ib[(s3 >> 8) & 255] << 8 | ib[s2 & 255]) ^ k[41],
                           (ib[s2 >> 24] << 24 | ib[(s1 >> 16) & 255] << 16 | ib[(s0 >> 8) & 255] << 8 | ib[s3 & 255]) ^ k[42],
                           (ib[s3 >> 24] << 24 | ib[(s2 >> 16) & 255] << 16 | ib[(s1 >> 8) & 255] << 8 | ib[s0 & 255]) ^ k[43])

    def cbc_decrypt(self, data, iv):
        out, previous = [], iv
        for i in range(0, len(data) - len(data) % 16, 16):
            block = data[i:i + 16]
            plain = self.decrypt_block(block)
            out.append(bytes(a ^ b for a, b in zip(plain, previous)))
            previous = block
        return b''.join(out)


# ---- The trophy pack -----------------------------------------------------------------------

class TrophyError(Exception):
    pass


_MASTER = None


def title_key(npcommid):
    """AES key of a set: its NP communication id (padded to a block) encrypted with the trophy key."""
    global _MASTER
    _MASTER = _MASTER or AES128(TROPHY_KEY)
    return AES128(_MASTER.encrypt_block(npcommid.encode('ascii').ljust(16, b'\0')))


def read_trp(path):
    """{entry name: (flag, bytes)} of a .trp file."""
    data = Path(path).read_bytes()
    if len(data) < 0x60 or struct.unpack('>I', data[:4])[0] != TRP_MAGIC:
        raise TrophyError(f'{path}: not a trophy pack')
    count, entry_size = struct.unpack('>II', data[16:24])
    if entry_size < 52 or entry_size > 4096 or count > 4096 or 0x60 + count * entry_size > len(data):
        raise TrophyError(f'{path}: bad trophy pack index')
    entries = {}
    for i in range(count):
        at = 0x60 + i * entry_size
        name = data[at:at + 32].split(b'\0', 1)[0].decode('ascii', 'replace')
        offset, size, flag = struct.unpack('>QQI', data[at + 32:at + 52])
        if offset + size <= len(data):
            entries[name] = (flag, data[offset:offset + size])
    return entries


def decrypt_esfm(raw, key):
    """The XML text of an ESFM entry (first block = IV; the plain text starts after a zero block)."""
    if len(raw) < 32:
        raise TrophyError('trophy text is too short')
    plain = key.cbc_decrypt(raw[16:], raw[:16])
    end = plain.rfind(b'>')
    if end < 0:
        raise TrophyError('trophy text did not decrypt')
    return plain[:end + 1].decode('utf-8', 'replace')


def key_fits(raw, key):
    """The first plain block of an ESFM entry is all zero when the key is right."""
    return len(raw) >= 16 and key.decrypt_block(raw[:16]) == bytes(16)


def find_npcommid(raw, game_dir, wanted):
    """The NP communication id whose key opens `raw` (an ESFM entry): ids in npbind.dat, the
    collection's own, then every number."""
    global _MASTER
    candidates = []
    try:
        npbind = (Path(game_dir) / 'sce_sys' / 'npbind.dat').read_bytes()
        candidates += [m.decode('ascii') for m in re.findall(rb'NPWR\d{5}_\d\d', npbind)]
    except OSError:
        pass
    candidates += [wanted] + [npcommid for _filename, npcommid in SETS.values()]
    master = _MASTER or AES128(TROPHY_KEY)
    _MASTER = master
    for npcommid in dict.fromkeys(candidate for candidate in candidates if candidate):
        if key_fits(raw, title_key(npcommid)):
            return npcommid
    for number in range(100000):
        npcommid = f'NPWR{number:05d}_00'
        if key_fits(raw, AES128(master.encrypt_block(npcommid.encode('ascii').ljust(16, b'\0')))):
            return npcommid
    raise TrophyError('no trophy key fits this pack')


def parse_xml(text):
    """{'title', 'detail', 'trophies': {id: {...}}} of a decrypted TROPCONF/TROP xml."""
    root = ET.fromstring(text)
    result = {'npcommid': (root.findtext('npcommid') or '').strip(), 'title': (root.findtext('title-name') or '').strip(),
              'detail': (root.findtext('title-detail') or '').strip(), 'groups': len(root.findall('group')),
              'trophies': {}}
    for node in root.iter('trophy'):
        try:
            number = int(node.get('id'))
        except (TypeError, ValueError):
            continue
        result['trophies'][number] = {
            'grade': node.get('ttype', 'B'), 'hidden': node.get('hidden') == 'yes',
            'group': node.get('gid', ''), 'name': (node.findtext('name') or '').strip(),
            'detail': (node.findtext('detail') or '').strip()}
    return result


def load_trp(trp_path, game_dir=None, lang=1, wanted=''):
    """The set in a trophy pack: {'npcommid', 'title', 'detail', 'groups', 'trophies': {id: {...}}}.
    Texts are in the console language when the pack has it (TROP_<lang>.ESFM), else the default."""
    entries = read_trp(trp_path)
    conf = entries.get('TROPCONF.ESFM')
    if not conf:
        raise TrophyError(f'{trp_path}: no TROPCONF.ESFM')
    npcommid = find_npcommid(conf[1], game_dir or Path(trp_path).parent.parent.parent, wanted)
    key = title_key(npcommid)
    try:
        structure = parse_xml(decrypt_esfm(conf[1], key))
    except ET.ParseError as error:
        raise TrophyError(f'{trp_path}: TROPCONF.ESFM: {error}') from error
    for name in dict.fromkeys((f'TROP_{int(lang):02d}.ESFM', 'TROP.ESFM')):
        texts = entries.get(name)
        if not texts:
            continue
        try:
            named = parse_xml(decrypt_esfm(texts[1], key))
        except (TrophyError, ET.ParseError):
            continue
        structure['title'] = named.get('title') or structure.get('title', '')
        structure['detail'] = named.get('detail') or structure.get('detail', '')
        for number, trophy in named['trophies'].items():
            target = structure['trophies'].setdefault(number, dict(trophy))
            target['name'] = trophy.get('name', '')
            target['detail'] = trophy.get('detail', '')
        break
    structure['npcommid'] = npcommid
    return structure


# ---- The text cache the runtime reads (names.txt in <user>/trophy) ------------------------------

def escape(text):
    return text.replace('\\', '\\\\').replace('\t', '\\t').replace('\r', '').replace('\n', '\\n')


def unescape(text):
    out, i = [], 0
    while i < len(text):
        if text[i] == '\\' and i + 1 < len(text):
            out.append({'t': '\t', 'n': '\n'}.get(text[i + 1], text[i + 1]))
            i += 2
        else:
            out.append(text[i])
            i += 1
    return ''.join(out)


def write_cache(sets, path, stamp):
    """Writes {list number: set} as tab-separated lines (gow3-trophies.cpp reads the same format)."""
    lines = ['\t'.join([CACHE_HEADER, str(CACHE_FORMAT), stamp])]
    for list_no in sorted(sets):
        info = sets[list_no]
        lines.append('\t'.join(['set', str(list_no), info.get('npcommid', ''),
                                escape(info.get('title', '')), escape(info.get('detail', ''))]))
        for number, trophy in sorted(info['trophies'].items()):
            grade = trophy.get('grade', 'B')
            if grade not in ('P', 'G', 'S', 'B'):
                grade = 'B'
            lines.append('\t'.join(['trophy', str(list_no), str(number), grade,
                                    '1' if trophy.get('hidden') else '0',
                                    escape(trophy.get('name', '')), escape(trophy.get('detail', ''))]))
    tmp = Path(str(path) + '.tmp')
    try:
        Path(path).parent.mkdir(parents=True, exist_ok=True)
        tmp.write_text('\n'.join(lines) + '\n', encoding='utf-8', newline='\n')
        os.replace(tmp, path)
        return True
    except OSError as error:
        print(f'Trophy names: cannot write {path}: {error}')
        try:
            tmp.unlink()
        except OSError:
            pass
        return False


def read_cache(path):
    """The cache written by write_cache(), or None when it is missing, damaged or another format."""
    try:
        lines = Path(path).read_text(encoding='utf-8').splitlines()
    except (OSError, UnicodeError):
        return None
    if not lines:
        return None
    header = lines[0].split('\t')
    if len(header) < 2 or header[0] != CACHE_HEADER or header[1] != str(CACHE_FORMAT):
        return None
    info = {'stamp': header[2] if len(header) > 2 else '', 'sets': {}}
    for line in lines[1:]:
        part = line.split('\t')
        if part[0] == 'set' and len(part) >= 5:
            try:
                list_no = int(part[1])
            except ValueError:
                continue
            info['sets'][list_no] = {'npcommid': part[2], 'title': unescape(part[3]),
                                     'detail': unescape(part[4]), 'trophies': {}}
        elif part[0] == 'trophy' and len(part) >= 7:
            try:
                list_no, number = int(part[1]), int(part[2])
            except ValueError:
                continue
            entry = info['sets'].get(list_no)
            if entry is None:
                continue
            entry['trophies'][number] = {'grade': part[3], 'hidden': part[4] == '1',
                                         'name': unescape(part[5]), 'detail': unescape(part[6])}
    return info if info['sets'] else None


def _unlock_state(path):
    """{trophy id: unix timestamp} from the runtime's trophyNN.txt (an "id time" line each)."""
    unlocks = {}
    try:
        lines = Path(path).read_text(encoding='utf-8', errors='replace').splitlines()
    except OSError:
        return unlocks
    for line in lines:
        parts = line.split()
        if len(parts) < 2:
            continue
        try:
            number, when = int(parts[0]), int(parts[1])
        except ValueError:
            continue
        if 0 <= number < 128 and when >= 0:
            unlocks.setdefault(number, when)
    return unlocks


def export_shadps4_xml(user_dir, out_dir=None):
    """Write shadPS4-compatible <NPWRxxxxx_00>.XML trophy progress files for front-ends such as
    Playnite's trophy plugin (#396). Reads <user>/trophy/names.txt and trophyNN.txt and writes to
    <user>/trophy (or out_dir). Returns the written/existing XML paths; never raises for an
    unreadable or absent trophy pack."""
    trophy_dir = Path(user_dir) / 'trophy'
    info = read_cache(trophy_dir / CACHE_NAME)
    if not info:
        return []
    target_dir = Path(out_dir) if out_dir is not None else trophy_dir
    try:
        target_dir.mkdir(parents=True, exist_ok=True)
    except OSError as error:
        print(f'Trophy XML: cannot create {target_dir}: {error}')
        return []
    files = []
    for list_no, entry in sorted(info['sets'].items()):
        npcommid = entry.get('npcommid') or SETS.get(list_no, ('', ''))[1]
        if not re.fullmatch(r'NPWR\d{5}_\d\d', npcommid):
            continue
        unlocks = _unlock_state(trophy_dir / f'trophy{int(list_no):02d}.txt')
        root = ET.Element('trophyconf', {'version': '1.1'})
        ET.SubElement(root, 'npcommid').text = npcommid
        ET.SubElement(root, 'title-name').text = entry.get('title', '')
        ET.SubElement(root, 'title-detail').text = entry.get('detail', '')
        for number, trophy in sorted(entry['trophies'].items()):
            grade = trophy.get('grade', 'B')
            if grade not in ('P', 'G', 'S', 'B'):
                grade = 'B'
            attrs = {'id': f'{int(number):03d}', 'ttype': grade,
                     'hidden': 'yes' if trophy.get('hidden') else 'no', 'pid': '-1'}
            if number in unlocks:
                attrs['unlockstate'] = 'true'
                attrs['timestamp'] = str(unlocks[number])
            node = ET.SubElement(root, 'trophy', attrs)
            ET.SubElement(node, 'name').text = trophy.get('name', '')
            ET.SubElement(node, 'detail').text = trophy.get('detail', '')
        ET.indent(root, space='  ')
        text = '<?xml version="1.0" encoding="utf-8"?>\n' + ET.tostring(root, encoding='unicode') + '\n'
        path = target_dir / f'{npcommid}.XML'
        try:
            if path.read_text(encoding='utf-8') == text:
                files.append(path)
                continue
        except OSError:
            pass
        temporary = Path(str(path) + '.tmp')
        try:
            temporary.write_text(text, encoding='utf-8', newline='\n')
            os.replace(temporary, path)
            files.append(path)
        except OSError as error:
            print(f'Trophy XML: cannot write {path}: {error}')
            try:
                temporary.unlink()
            except OSError:
                pass
    return files


def prepare(game_dir, out_dir, lang=1):
    """Writes the names cache of every trophy pack present in game_dir into out_dir (default:
    <user>/trophy/names.txt). Reuses a cache made from the same pack files and language; returns
    its path, or None when the game has no readable trophy pack (a stale cache is removed)."""
    game_dir, out_dir = Path(game_dir), Path(out_dir)
    cache = out_dir / CACHE_NAME
    packs = []
    for list_no, (filename, wanted) in sorted(SETS.items()):
        path = game_dir / 'sce_sys' / 'trophy' / filename
        try:
            if path.is_file():
                stat = path.stat()
                packs.append((list_no, filename, wanted, path, stat))
        except OSError:
            continue
    if not packs:
        try:
            cache.unlink()
        except OSError:
            pass
        return None
    stamp = ';'.join([f'format={CACHE_FORMAT}', f'lang={int(lang)}'] + [
        f'{list_no}:{filename}:{stat.st_size}:{stat.st_mtime_ns}:{path.resolve()}'
        for list_no, filename, _wanted, path, stat in packs])
    stamp = stamp.replace('\t', ' ').replace('\r', ' ').replace('\n', ' ')
    current = read_cache(cache)
    if current and current.get('stamp') == stamp:
        return cache
    try:
        out_dir.mkdir(parents=True, exist_ok=True)
    except OSError as error:
        print(f'Trophy names: cannot create {out_dir}: {error}')
        return None
    sets = {}
    for list_no, filename, wanted, path, _stat in packs:
        try:
            sets[list_no] = load_trp(path, game_dir, lang, wanted)
        except Exception as error:  # optional feature: one bad pack must not stop the others
            print(f'Trophy names: {filename}: {error}')
            continue
    if not sets:
        try:
            cache.unlink()
        except OSError:
            pass
        return None
    if not write_cache(sets, cache, stamp):
        return None
    total = sum(len(info['trophies']) for info in sets.values())
    print(f'Trophy names: {total} names in {len(sets)} set(s)')
    return cache


def main():
    for stream in (sys.stdout, sys.stderr):  # titles may carry a trademark sign; the console may be GBK
        if stream:
            stream.reconfigure(encoding='utf-8', errors='replace')
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('game', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--lang', type=int, default=1)
    args = parser.parse_args()
    try:
        prepare(args.game, args.out, args.lang)
    except Exception as error:  # trophies are optional: never keep a game from starting
        print(f'Trophy names: {error}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
