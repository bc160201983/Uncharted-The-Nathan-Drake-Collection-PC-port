"""Atomic launcher settings writes (launcher/atomic_io.py, adapted from Supermedo PR #605)."""
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

from paths import ROOT

sys.path.insert(0, str(ROOT.parent / 'launcher'))
import atomic_io


class AtomicWriteTests(unittest.TestCase):
    def test_complete_file_replaces_previous_contents(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'probe.ini'
            path.write_text('old\n', encoding='utf-8')
            atomic_io.atomic_write_text(path, 'new=1\n')
            self.assertEqual(path.read_text(encoding='utf-8'), 'new=1\n')
            self.assertEqual(list(path.parent.glob(f'.{path.name}.*.tmp')), [])

    def test_replace_failure_preserves_previous_contents(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'probe.ini'
            path.write_text('old\n', encoding='utf-8')
            with mock.patch.object(atomic_io.os, 'replace', side_effect=PermissionError('busy')):
                with self.assertRaises(PermissionError):
                    atomic_io.atomic_write_text(path, 'new\n', retries=1, retry_delay=0)
            self.assertEqual(path.read_text(encoding='utf-8'), 'old\n')
            self.assertEqual(list(path.parent.glob(f'.{path.name}.*.tmp')), [])

    def test_transient_sharing_violation_is_retried(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'probe.ini'
            path.write_text('old\n', encoding='utf-8')
            real_replace = os.replace
            calls = []

            def flaky(source, target):
                calls.append(1)
                if len(calls) == 1:
                    raise PermissionError('sharing violation')
                return real_replace(source, target)

            with mock.patch.object(atomic_io.os, 'replace', side_effect=flaky):
                atomic_io.atomic_write_text(path, 'new\n', retries=2, retry_delay=0)
            self.assertEqual(len(calls), 2)
            self.assertEqual(path.read_text(encoding='utf-8'), 'new\n')
            self.assertEqual(list(path.parent.glob(f'.{path.name}.*.tmp')), [])

    def test_write_failure_before_replace_preserves_previous_and_removes_temp(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'probe.ini'
            path.write_bytes(b'old')
            with mock.patch.object(atomic_io.os, 'replace') as replace:
                with self.assertRaises(UnicodeEncodeError):
                    atomic_io.atomic_write_text(path, '\ud800')
                replace.assert_not_called()
            self.assertEqual(path.read_bytes(), b'old')
            self.assertEqual(list(path.parent.iterdir()), [path])

    def test_missing_parent_is_created(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'nested' / 'probe.ini'
            atomic_io.atomic_write_text(path, 'a=1\n')
            self.assertEqual(path.read_text(encoding='utf-8'), 'a=1\n')

    def test_launcher_writes_ini_through_atomic_helper(self):
        source = (ROOT.parent / 'launcher' / 'uncharted_launcher.pyw').read_text(encoding='utf-8')
        self.assertIn('import atomic_io', source)
        body = source[source.index('def write_ini('):source.index('def load_config_file(')]
        self.assertIn('atomic_write_text', body)
        self.assertNotIn('path.write_text', body)


if __name__ == '__main__':
    unittest.main()
