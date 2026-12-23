"""Regression tests for per-port config isolation (#51) and manifest v2 auto-healing."""
from paths import ROOT
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))
import run as bb_run


class PortIsolationTests(unittest.TestCase):
    def test_ignores_shared_appdata_bbport_launcher_settings(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            appdata = root / 'AppData' / 'Roaming'
            other_port = appdata / 'bbport-launcher'
            other_port.mkdir(parents=True)
            (other_port / 'settings.json').write_text(json.dumps({
                'user_dir': str(root / 'LanternEngine' / 'user'),
                'mods_dir': str(root / 'LanternEngine' / 'mods'),
                'patches_dir': str(root / 'LanternEngine' / 'patches'),
                'game_dir': str(root / 'LanternEngine' / 'game'),
            }), encoding='utf-8')

            xdg = root / 'xdg_config'
            legacy = xdg / 'bb_vulkan-launcher'
            legacy.mkdir(parents=True)
            (legacy / 'settings.json').write_text(json.dumps({
                'user_dir': str(root / 'LegacyPort' / 'user'),
                'mods_dir': str(root / 'LegacyPort' / 'mods'),
            }), encoding='utf-8')

            data = root / 'bb_pc_vulkan'
            data.mkdir()
            (data / 'bbport.ini').write_text('fps_limit=60\n', encoding='utf-8')

            env = {'BB_CONFIG': str(data / 'bbport.ini')}
            with mock.patch.dict(os.environ, {'APPDATA': str(appdata), 'XDG_CONFIG_HOME': str(xdg)}, clear=False):
                with mock.patch.object(bb_run, '_discover_game_dir', return_value=''):
                    bb_run._load_saved_launcher_and_ini(env, data)

            self.assertNotIn('BB_USER_DIR', env)
            self.assertNotIn('BB_MODS_DIR', env)
            self.assertNotIn('BB_PATCHES_DIR', env)
            self.assertNotIn('BB_GAME_DIR', env)

    def test_write_launch_env_emits_manifest_version_3(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = root / 'out'
            out.mkdir()
            bb_run._write_launch_env(
                out,
                root / 'bin' / 'Bloodborne.exe',
                root,
                root / 'CUSA00900',
                root / 'user',
                {'BB_CONFIG': str(root / 'bbport.ini')},
            )
            txt = (out / 'launch_env.txt').read_text(encoding='utf-8')
            self.assertIn('MANIFEST_VERSION=3\n', txt)
            self.assertIn(f'USER={root / "user"}\n', txt)
            self.assertNotIn('ENV:BB_OBJECT_MOTION=', txt)

    def test_explicit_ini_mods_dir_populates_bb_mods_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            shared_mods = root / 'SharedExternalMods'
            shared_mods.mkdir()
            data = root / 'bb_pc_vulkan'
            data.mkdir()
            (data / 'bbport.ini').write_text(
                f'fps_limit=60\nmods_dir={shared_mods}\n', encoding='utf-8'
            )

            env = {'BB_CONFIG': str(data / 'bbport.ini')}
            with mock.patch.object(bb_run, '_discover_game_dir', return_value=''):
                bb_run._load_saved_launcher_and_ini(env, data)

            self.assertEqual(env.get('BB_MODS_DIR'), str(shared_mods))
            self.assertEqual(env.get('BB_MODS_CONFIG'), str(data / 'mods.json'))


if __name__ == '__main__':
    unittest.main()
