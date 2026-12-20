from paths import ROOT
import os
import struct
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest import mock

import game_check
from test_prepare import fixture


def dcx(payload, packed=None):
    """A DFLT .dcx file as the game's (sizes big-endian, zlib data at 0x4C)."""
    packed = zlib.compress(payload) if packed is None else packed
    header = bytearray(0x4C)
    header[0:4], header[0x18:0x1C], header[0x24:0x28], header[0x28:0x2C] = (
        b'DCX\0', b'DCS\0', b'DCP\0', b'DFLT')
    struct.pack_into('>II', header, 0x1C, len(payload), len(packed))
    header[0x44:0x48] = b'DCA\0'
    return bytes(header) + packed


def param_sfo(entries):
    """A minimal param.sfo with UTF-8 string entries."""
    keys = b''.join(k.encode() + b'\0' for k in entries)
    values = [v.encode() + b'\0' for v in entries.values()]
    count = len(entries)
    key_table = 20 + 16 * count
    data_table = key_table + len(keys)
    data = bytearray(struct.pack('<4sIIII', b'\0PSF', 0x101, key_table, data_table, count))
    key_off = data_off = 0
    for key, value in zip(entries, values):
        data += struct.pack('<HHIII', key_off, 0x204, len(value), len(value), data_off)
        key_off += len(key) + 1
        data_off += len(value)
    return bytes(data + keys + b''.join(values))


class GameCheckTests(unittest.TestCase):
    def game(self, title, version, eboot=None):
        path = Path(self.tmp.name)
        (path / 'sce_sys').mkdir(exist_ok=True)
        (path / 'sce_sys/param.sfo').write_bytes(param_sfo({'APP_VER': version, 'TITLE_ID': title}))
        (path / 'eboot.bin').write_bytes(fixture() if eboot is None else eboot)
        return path

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        os.environ.pop('BB_SKIP_GAME_CHECK', None)

    def tearDown(self):
        self.tmp.cleanup()

    def test_base_game_without_the_update(self):
        self.assertEqual(game_check.problem(self.game('CUSA03173', '01.00')),
                         ('missing_update', 'CUSA03173', '01.00'))

    def test_update_metadata_with_an_old_executable(self):
        self.assertEqual(game_check.problem(self.game('CUSA03173', '01.09'))[0], 'wrong_eboot')

    def test_other_edition(self):
        # The EU alpha test: not a retail release.
        self.assertEqual(game_check.problem(self.game('CUSA01322', '01.09'))[0], 'other_title')

    def test_unreadable_executable(self):
        self.assertEqual(game_check.problem(self.game('CUSA03173', '01.09', b'junk'))[0], 'unreadable')

    def test_supported_image_passes(self):
        game = self.game('CUSA03173', '01.09')
        with mock.patch.object(game_check, 'SUPPORTED_IMAGE', game_check.image_sha256(game)):
            self.assertIsNone(game_check.problem(game))

    def shaders(self, game, data):
        folder = game / game_check.CHECKED_FOLDER
        folder.mkdir(parents=True, exist_ok=True)
        (folder / 'gxshader.shaderbnd.dcx').write_bytes(data)

    def test_intact_shaders_pass(self):
        game = self.game('CUSA03173', '01.09')
        self.shaders(game, dcx(bytes(range(256)) * 64))
        with mock.patch.object(game_check, 'SUPPORTED_IMAGE', game_check.image_sha256(game)):
            self.assertIsNone(game_check.problem(game))

    def test_damaged_shaders(self):
        # As LibOrbisPkg on .NET 6+ (issue #81): part of the data replaced by stale bytes.
        game = self.game('CUSA03173', '01.09')
        packed = bytearray(zlib.compress(os.urandom(4096)))
        packed[len(packed) // 2:] = packed[:len(packed) - len(packed) // 2]
        self.shaders(game, dcx(os.urandom(4096), bytes(packed)))
        with mock.patch.object(game_check, 'SUPPORTED_IMAGE', game_check.image_sha256(game)):
            self.assertEqual(game_check.problem(game)[0], 'damaged_files')
        self.assertEqual(game_check.broken_files(game),
                         [f'{game_check.CHECKED_FOLDER}/gxshader.shaderbnd.dcx'])

    def test_other_compressions_are_not_checked(self):
        game = self.game('CUSA03173', '01.09')
        data = bytearray(dcx(b'x' * 100))
        data[0x28:0x2C] = b'KRAK'
        self.shaders(game, bytes(data[:0x50]))
        self.assertEqual(game_check.broken_files(game), [])

    def test_every_retail_base_game_without_the_update(self):
        for title in game_check.SUPPORTED_TITLES:
            with self.subTest(title=title):
                self.assertEqual(game_check.problem(self.game(title, '01.00'))[0], 'missing_update')

    def test_eboot_with_the_60fps_patch(self):
        game = self.game('CUSA00900', '01.09')
        with mock.patch.object(game_check, 'LANCE_60FPS_IMAGE', game_check.image_sha256(game)):
            self.assertEqual(game_check.problem(game)[0], 'patched_eboot')

    def test_skip_switch(self):
        os.environ['BB_SKIP_GAME_CHECK'] = '1'
        self.assertIsNone(game_check.problem(self.game('CUSA03173', '01.00')))

    def test_every_problem_is_explained(self):
        for kind in ('missing_update', 'wrong_eboot', 'patched_eboot', 'other_title',
                     'unreadable', 'damaged_files', 'missing_base'):
            self.assertIn('CUSA', game_check.explain(kind, 'CUSA03173', '01.00'))

    def test_split_base_and_patch_sibling_folders_pass_from_either_folder(self):
        base = Path(self.tmp.name) / 'CUSA03173'
        patch = Path(self.tmp.name) / 'CUSA03173-patch'
        (base / 'sce_sys').mkdir(parents=True)
        (base / 'sce_module').mkdir(parents=True)
        (base / 'sce_module/libc.prx').write_bytes(b'libc')
        (base / 'sce_sys/param.sfo').write_bytes(param_sfo({'APP_VER': '01.00', 'TITLE_ID': 'CUSA03173'}))
        (base / 'eboot.bin').write_bytes(b'old 1.00 eboot')
        (patch / 'sce_sys').mkdir(parents=True)
        (patch / 'sce_sys/param.sfo').write_bytes(param_sfo({'APP_VER': '01.09', 'TITLE_ID': 'CUSA03173'}))
        (patch / 'eboot.bin').write_bytes(fixture())
        with mock.patch.object(game_check, 'SUPPORTED_IMAGE', game_check.image_sha256(patch)):
            self.assertIsNone(game_check.problem(base))
            self.assertIsNone(game_check.problem(patch))
            self.assertEqual(game_check.resolve_patch_pair(base), (base, patch))
            self.assertEqual(game_check.resolve_patch_pair(patch), (base, patch))

    def _make_base_cusa00900(self, root):
        game = root / 'CUSA00900'
        (game / 'sce_sys').mkdir(parents=True)
        (game / 'sce_module').mkdir(parents=True)
        (game / 'sce_module/libc.prx').write_bytes(b'libc')
        (game / 'sce_sys/param.sfo').write_bytes(param_sfo({'APP_VER': '01.09', 'TITLE_ID': 'CUSA00900'}))
        (game / 'eboot.bin').write_bytes(b'eboot')
        return game

    def test_addcont_auto_detects_sibling_dlc_with_param_sfo(self):
        root = Path(self.tmp.name)
        game = self._make_base_cusa00900(root)
        dlc = root / 'CUSA00900-dlc'
        (dlc / 'sce_sys').mkdir(parents=True)
        (dlc / 'sce_sys/param.sfo').write_bytes(param_sfo({
            'CATEGORY': 'ac',
            'TITLE_ID': 'CUSA00900',
            'CONTENT_ID': 'UP9000-CUSA00900_00-SPEXPANSIONDLC03',
        }))
        user = root / 'user'
        active = game_check.sync_addcont(game, user)
        dst = user / 'addcont' / 'CUSA00900' / 'SPEXPANSIONDLC03'
        self.assertEqual(active, [('CUSA00900', 'SPEXPANSIONDLC03', dst)])
        self.assertTrue((dst / 'sce_sys/param.sfo').is_file())

    def test_addcont_auto_detects_shadps4_layout(self):
        root = Path(self.tmp.name)
        game = self._make_base_cusa00900(root / 'games')
        shad_dlc = root / 'user' / 'addcont' / 'CUSA00900' / 'SPEXPANSIONDLC03'
        shad_dlc.mkdir(parents=True)
        port_user = root / 'port_user'
        active = game_check.sync_addcont(game, port_user)
        dst = port_user / 'addcont' / 'CUSA00900' / 'SPEXPANSIONDLC03'
        self.assertEqual(active, [('CUSA00900', 'SPEXPANSIONDLC03', dst)])
        self.assertTrue(dst.is_dir())

    def test_addcont_auto_detects_pkg_content_id_sibling(self):
        root = Path(self.tmp.name)
        game = self._make_base_cusa00900(root)
        dlc = root / 'UP9000-CUSA00900_00-SPEXPANSIONDLC03'
        dlc.mkdir(parents=True)
        user = root / 'user'
        active = game_check.sync_addcont(game, user)
        dst = user / 'addcont' / 'CUSA00900' / 'SPEXPANSIONDLC03'
        self.assertEqual(active, [('CUSA00900', 'SPEXPANSIONDLC03', dst)])
        self.assertTrue(dst.is_dir())

    def test_addcont_does_not_fabricate_when_no_dlc_present(self):
        root = Path(self.tmp.name)
        game = self._make_base_cusa00900(root)
        user = root / 'user'
        active = game_check.sync_addcont(game, user)
        self.assertEqual(active, [])
        self.assertFalse((user / 'addcont').exists())

    def test_addcont_rejects_mismatched_region_dlc(self):
        root = Path(self.tmp.name)
        game = self._make_base_cusa00900(root)
        wrong_dlc = root / 'CUSA00207-dlc'
        (wrong_dlc / 'sce_sys').mkdir(parents=True)
        (wrong_dlc / 'sce_sys/param.sfo').write_bytes(param_sfo({
            'CATEGORY': 'ac',
            'TITLE_ID': 'CUSA00207',
            'CONTENT_ID': 'EP9000-CUSA00207_00-SPEXPANSIONDLC03',
        }))
        user = root / 'user'
        self.assertEqual(game_check.sync_addcont(game, user), [])
        self.assertFalse((user / 'addcont').exists())

    def test_addcont_skips_goty_edition(self):
        root = Path(self.tmp.name)
        goty = root / 'CUSA03173'
        (goty / 'sce_sys').mkdir(parents=True)
        (goty / 'sce_sys/param.sfo').write_bytes(param_sfo({'APP_VER': '01.09', 'TITLE_ID': 'CUSA03173'}))
        (goty / 'eboot.bin').write_bytes(b'eboot')
        (root / 'SPEXPANSIONDLC03').mkdir(parents=True)
        self.assertEqual(game_check.discover_addcont(goty), [])


if __name__ == '__main__':
    unittest.main()
