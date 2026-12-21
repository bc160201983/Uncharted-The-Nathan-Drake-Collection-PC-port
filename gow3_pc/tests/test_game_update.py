from paths import ROOT  # noqa: F401  (puts scripts/ on the path)
import os
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import game_update
from mods import is_link


def write(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content)


class GameUpdateTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root, True)
        self.base, self.update, self.out = self.root / 'base', self.root / 'update', self.root / 'out'
        write(self.base / 'eboot.bin', 'base eboot')
        write(self.base / 'EXEC/WAD/A.WAD', 'wad')
        write(self.base / 'sce_sys/icon0.png', 'old icon')
        write(self.update / 'eboot.bin', 'update eboot')
        write(self.update / 'SCE_SYS/param.sfo', 'new sfo')
        write(self.update / 'SCE_SYS/icon0.png', 'new icon')

    def view(self, ids=('CUSA01623', 'CUSA01623')):
        with mock.patch('patches.game_title_id', side_effect=list(ids)):
            return game_update.create_view(self.base, self.update, self.out)

    def test_update_files_replace_base_files_and_the_rest_stays(self):
        view = self.view()
        self.assertEqual((view / 'eboot.bin').read_text(), 'update eboot')
        self.assertEqual((view / 'EXEC/WAD/A.WAD').read_text(), 'wad')
        self.assertEqual((view / 'sce_sys/icon0.png').read_text(), 'new icon')
        self.assertEqual((view / 'sce_sys/param.sfo').read_text(), 'new sfo')
        self.assertEqual([p.name for p in view.iterdir() if p.name.lower() == 'sce_sys'], ['sce_sys'])

    def test_folders_the_update_leaves_alone_are_linked_whole(self):
        view = self.view()
        self.assertTrue(is_link(view / 'EXEC'))
        self.assertFalse(is_link(view / 'sce_sys'))  # merged: base and update files together

    def test_removing_the_view_leaves_the_dumps_whole(self):
        view = self.view()
        game_update.remove_view(view)
        self.assertFalse(view.exists())
        self.assertEqual((self.base / 'EXEC/WAD/A.WAD').read_text(), 'wad')
        self.assertEqual((self.base / 'sce_sys/icon0.png').read_text(), 'old icon')
        self.assertEqual((self.update / 'SCE_SYS/param.sfo').read_text(), 'new sfo')

    def test_dumps_are_not_modified(self):
        self.view()
        self.assertEqual((self.base / 'eboot.bin').read_text(), 'base eboot')
        self.assertEqual((self.base / 'sce_sys/icon0.png').read_text(), 'old icon')

    def test_different_titles_and_nested_folders_are_refused(self):
        with self.assertRaises(ValueError):
            self.view(('CUSA01623', 'CUSA01715'))
        with mock.patch('patches.game_title_id', return_value='CUSA01623'):
            with self.assertRaises(ValueError):
                game_update.create_view(self.base, self.base / 'EXEC', self.out)
        self.assertEqual(list(self.out.iterdir()) if self.out.exists() else [], [])

    def test_an_update_that_kept_no_param_sfo_is_accepted(self):
        # 24 Nov 2026 (#322): the launcher, the probe and this module required the update's
        # sce_sys/param.sfo, so an extracted 1.02 that had none was dropped and the games ran 1.00.
        (self.update / 'SCE_SYS/param.sfo').unlink()
        write(self.base / 'sce_sys/param.sfo', 'base sfo')
        with mock.patch('patches.game_title_id', side_effect=['CUSA01399', None]):
            view = game_update.create_view(self.base, self.update, self.out)
        try:
            self.assertEqual((view / 'eboot.bin').read_text(), 'update eboot')
            # The base supplies the region metadata the update does not carry.
            self.assertEqual((view / 'sce_sys/param.sfo').read_text(), 'base sfo')
        finally:
            game_update.remove_view(view)


    def test_views_of_dead_processes_are_removed_and_live_ones_kept(self):
        # 24 Nov 2026 (#387): STOP kills the wrapper without its finally; the view it made must not
        # pile up, while another running window's view must survive.
        out = self.root / 'views'
        out.mkdir()
        dead = out / 'game-update-dead'
        dead.mkdir()
        (dead / '.probe-pid').write_text('999999')  # no such process
        alive = out / 'game-update-alive'
        alive.mkdir()
        (alive / '.probe-pid').write_text(str(os.getpid()))
        legacy = out / 'game-update-legacy'
        legacy.mkdir()  # no marker: only removed once it is old
        self.assertEqual(game_update.remove_stale_views(out), 1)
        self.assertFalse(dead.exists())
        self.assertTrue(alive.exists())
        self.assertTrue(legacy.exists())
        old = legacy.stat().st_mtime - 2 * 86400
        os.utime(legacy, (old, old))
        self.assertEqual(game_update.remove_stale_views(out), 1)
        self.assertFalse(legacy.exists())
        self.assertTrue(alive.exists())


if __name__ == '__main__':
    unittest.main()
