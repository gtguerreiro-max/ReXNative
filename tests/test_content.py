"""The install disc's packages (rexnative/content.py): found, installed, recorded, not installed
twice, not sent to the Deck. Run: python -m unittest discover -s tests"""
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from rexnative import content, deck, dlc, stfs  # noqa: E402

TITLE = 0x545408A7
COMMON = '0' * 16


def make_package(path, title, kind, files, name='test package'):
    """A read-only STFS package holding files ({name: bytes}, each under 4 KB): the header (data
    from 0xA000), the level-0 hash table, the file table, then one block a file."""
    head = bytearray(0xA000)
    head[0:4] = b'CON '
    struct.pack_into('>I', head, 0x340, 0x971A)
    struct.pack_into('>I', head, 0x344, kind)
    struct.pack_into('>I', head, 0x360, title)
    vd = bytearray(0x24)
    vd[0] = 0x24
    vd[2] = 1  # read-only: one hash table a level
    struct.pack_into('<H', vd, 3, 1)  # the file table: one block
    vd[5:8] = (0).to_bytes(3, 'little')  # at data block 0
    head[0x379:0x379 + 0x24] = vd
    shown = name.encode('utf-16-be')
    head[0x411:0x411 + len(shown)] = shown
    table = bytearray(0x1000)
    blocks = []
    for i, (fname, data) in enumerate(sorted(files.items())):
        assert len(data) <= 0x1000
        e = bytearray(0x40)
        e[:len(fname)] = fname.encode('ascii')
        e[0x28] = 0x40 | len(fname)  # contiguous
        e[0x29:0x2C] = (1).to_bytes(3, 'little')
        e[0x2C:0x2F] = (1).to_bytes(3, 'little')
        e[0x2F:0x32] = (1 + i).to_bytes(3, 'little')
        struct.pack_into('>h', e, 0x32, -1)
        struct.pack_into('>I', e, 0x34, len(data))
        table[i * 0x40:(i + 1) * 0x40] = e
        blocks.append(bytes(data).ljust(0x1000, b'\0'))
    with open(path, 'wb') as f:
        # Data block n is at physical block n + 1 (the hash table first), from 0xA000.
        f.write(bytes(head) + b'\0' * 0x1000 + bytes(table) + b''.join(blocks))


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='rexnative-content-')
        self.work = os.path.join(self.tmp, 'game')
        self.data = os.path.join(self.work, 'game-data')
        os.makedirs(os.path.join(self.data, 'Disc2'))
        with open(os.path.join(self.work, 'prepare.json'), 'w') as f:
            json.dump({'steps': {}, 'xex': {'title_id': '%08X' % TITLE}}, f)
        self.title = mock.patch.object(content, '_title', lambda work, status=None: TITLE)
        self.title.start()
        # dlc.install reads the title from the game's xex.
        self.xex = mock.patch.object(dlc.xex, 'read', lambda p: {'title_id': '%08X' % TITLE})
        self.xex.start()
        self.gx = mock.patch.object(dlc.title_update, 'game_xex',
                                    lambda w: os.path.join(w, 'game-data', 'default.xex'))
        self.gx.start()

    def tearDown(self):
        mock.patch.stopall()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def package(self, title_dir, kind_dir, name, title=TITLE, kind=0x00000002, files=None,
                disc='Disc2'):
        d = os.path.join(self.data, disc, 'content', COMMON, title_dir, kind_dir)
        os.makedirs(d, exist_ok=True)
        p = os.path.join(d, name)
        make_package(p, title, kind, files or {'part.rpf': b'partition ' + name.encode()})
        return p

    def installed_file(self, name, f='part.rpf'):
        return os.path.join(self.work, 'run', 'userdata', COMMON, '%08X' % TITLE, '00000002',
                            name, f)


class Install(Base):
    def test_reader_reads_the_test_package(self):
        p = self.package('545408A7', '00000002', '545408A700000000')
        pkg = stfs.Package(p)
        try:
            self.assertEqual((pkg.content_type, pkg.title_id), (2, TITLE))
            self.assertEqual([e['name'] for e in pkg.entries()], ['part.rpf'])
        finally:
            pkg.close()

    def test_installs_records_and_skips_unchanged(self):
        self.package('545408A7', '00000002', '545408A700000000')
        # A lower-case title folder (Forza Motorsport 4's disc), at the game's root.
        self.package('545408a7', '00000002', '545408A700000001', disc='')
        rec = content.update(self.work, log=lambda *a: None)
        self.assertNotIn('error', rec)
        self.assertEqual(sorted(rec['packages']), [
            'Disc2/content/%s/545408A7/00000002/545408A700000000' % COMMON,
            'content/%s/545408a7/00000002/545408A700000001' % COMMON])
        self.assertTrue(all(e['installed'] for e in rec['packages'].values()))
        with open(self.installed_file('545408A700000001'), 'rb') as f:
            self.assertEqual(f.read(), b'partition 545408A700000001')
        hdr = os.path.join(self.work, 'run', 'userdata', COMMON, '%08X' % TITLE, 'Headers',
                           '00000002', '545408A700000000.header')
        self.assertTrue(os.path.isfile(hdr))
        saved = json.load(open(os.path.join(self.work, 'prepare.json')))
        self.assertEqual(saved['steps']['disc_content'], rec)
        # Again: nothing installed again.
        with mock.patch.object(dlc, 'install', side_effect=AssertionError('installed again')):
            again = content.update(self.work, log=lambda *a: None)
        self.assertEqual(again['packages'], rec['packages'])

    def test_a_changed_or_missing_package_is_installed_again(self):
        p = self.package('545408A7', '00000002', '545408A700000000')
        self.package('545408A7', '00000002', '545408A700000001')
        content.update(self.work, log=lambda *a: None)
        make_package(p, TITLE, 2, {'part.rpf': b'a newer partition'})
        os.utime(p, (1, 1))
        shutil.rmtree(os.path.dirname(self.installed_file('545408A700000001')))
        calls = []
        real = dlc.install
        with mock.patch.object(dlc, 'install', lambda w, s, log: calls.append(s) or real(w, s, log)):
            rec = content.update(self.work, log=lambda *a: None)
        self.assertEqual(sorted(os.path.basename(x) for x in calls[0]),
                         ['545408A700000000', '545408A700000001'])
        with open(self.installed_file('545408A700000000'), 'rb') as f:
            self.assertEqual(f.read(), b'a newer partition')
        self.assertTrue(all(e['installed'] for e in rec['packages'].values()))

    def test_other_titles_and_types_left_out(self):
        self.package('FFED2000', '00000002', 'FFED200000000000', title=0xFFED2000)
        self.package('545408A7', '00009000', 'AVATARITEM', kind=0x00009000)
        rec = content.update(self.work, log=lambda *a: None)
        self.assertEqual(rec['packages'], {})
        self.assertEqual(len(rec['left_out']), 2)
        self.assertFalse(os.path.exists(os.path.join(self.work, 'run', 'userdata')))

    def test_none_on_the_disc_records_nothing(self):
        os.makedirs(os.path.join(self.data, 'Content', 'Anim'))  # a game's own Content folder
        self.assertEqual(content.update(self.work, log=lambda *a: None), {})
        self.assertNotIn('disc_content', json.load(open(os.path.join(self.work, 'prepare.json')))['steps'])

    def test_not_enough_free_space(self):
        self.package('545408A7', '00000002', '545408A700000000')
        with mock.patch.object(content.shutil, 'disk_usage',
                               lambda p: shutil._ntuple_diskusage(1, 1, 1024)):
            rec = content.update(self.work, log=lambda *a: None)
        self.assertIn('free', rec['error'])
        self.assertFalse(any(e['installed'] for e in rec['packages'].values()))
        self.assertFalse(os.path.exists(self.installed_file('545408A700000000')))

    def test_dropped_sources_stay_installed(self):
        self.package('545408A7', '00000002', '545408A700000000')
        content.update(self.work, log=lambda *a: None)
        freed = content.drop_sources(self.work, log=lambda *a: None)
        self.assertGreater(freed, 0)
        self.assertFalse(os.path.exists(os.path.join(self.data, 'Disc2', 'content')))
        self.assertTrue(os.path.isdir(os.path.join(self.data, 'Disc2')))
        rec = content.update(self.work, log=lambda *a: None)
        e = rec['packages']['Disc2/content/%s/545408A7/00000002/545408A700000000' % COMMON]
        self.assertTrue(e['installed'])
        self.assertEqual(e['source'], 'removed')
        self.assertTrue(os.path.isfile(self.installed_file('545408A700000000')))


class Deck(Base):
    def setUp(self):
        super().setUp()
        run = os.path.join(self.work, 'run')
        os.makedirs(run)
        open(os.path.join(run, 'game.exe'), 'wb').close()
        open(os.path.join(self.data, 'default.xex'), 'wb').close()

    def test_package_sends_the_installed_copy_not_the_disc_one(self):
        src = self.package('545408A7', '00000002', '545408A700000000')
        rel = 'game/Disc2/content/%s/545408A7/00000002/545408A700000000' % COMMON
        _, before = deck.package(self.work)
        self.assertIn(rel, [r for _, r in before])  # not installed yet: sent as it is
        content.update(self.work, log=lambda *a: None)
        _, items = deck.package(self.work)
        rels = [r for _, r in items]
        self.assertNotIn(rel, rels)
        self.assertIn('game/default.xex', rels)
        self.assertIn('userdata/%s/545408A7/00000002/545408A700000000/part.rpf' % COMMON, rels)
        self.assertIn('userdata/%s/545408A7/Headers/00000002/545408A700000000.header' % COMMON, rels)
        self.assertTrue(os.path.exists(src))  # left where it is

    def test_plan_removes_the_deck_copy_of_an_installed_package(self):
        self.package('545408A7', '00000002', '545408A700000000')
        content.update(self.work, log=lambda *a: None)
        _, items = deck.package(self.work)
        gone = ['game/' + r for r in content.deck_skip(self.work)]
        old = gone[0]
        d = deck.Deck.__new__(deck.Deck)
        ran = []
        d.files = lambda dest: {old: (5, 1), 'game/default.xex': (0, 0), 'saves/keep.dat': (1, 1)}
        d.run = lambda cmd, **k: ran.append(cmd) or ''
        d._plan('Games/ReXNative/game', items, lambda *a: None, gone)
        self.assertEqual(len(ran), 1)
        self.assertIn(old, ran[0])
        self.assertNotIn('saves/keep.dat', ran[0])

    def test_local_deck_links_installed_content(self):
        self.assertTrue('userdata/%s/545408A7/00000002/x/part.rpf' % COMMON
                        .startswith(deck.LocalDeck.LINKED))


if __name__ == '__main__':
    unittest.main()
