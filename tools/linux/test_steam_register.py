"""Unit tests for tools/linux/steam_register.py."""
from pathlib import Path
import tempfile
import unittest

import steam_register as sr


class SteamRegisterTest(unittest.TestCase):
    def test_vdf_roundtrip_and_dedupe(self):
        initial = {
            'shortcuts': {
                '0': {
                    'appid': 123456,
                    'AppName': 'Other Game',
                    'Exe': '/bin/other',
                    'StartDir': '/bin',
                    'tags': {'0': 'Fav'},
                },
                '1': {
                    'appid': 999,
                    'AppName': sr.APP_NAME,
                    'Exe': '/old/path',
                    'StartDir': '/old',
                    'tags': {'0': 'RPG'},
                },
            }
        }
        raw = sr.dump_binary_vdf(initial)
        parsed = sr.parse_binary_vdf(raw)
        self.assertEqual(parsed['shortcuts']['0']['AppName'], 'Other Game')
        updated, appid = sr.upsert_shortcut(
            parsed, exe='/new/Play Engage.sh', start_dir='/new', icon='/new/icon.png',
        )
        self.assertEqual(len(updated['shortcuts']), 2)
        self.assertEqual(updated['shortcuts']['1']['Exe'], '/new/Play Engage.sh')
        self.assertEqual(updated['shortcuts']['1']['tags'], {'0': 'RPG'})
        self.assertEqual(appid, sr.steam_shortcut_appid('/new/Play Engage.sh', sr.APP_NAME))
        self.assertTrue(appid & 0x80000000)

    def test_register_creates_backup_and_copies_grid_art(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'install'
            root.mkdir()
            (root / 'Play Engage.sh').write_text('#!/bin/sh\n', encoding='utf-8')
            art = Path(tmp) / 'art'
            art.mkdir()
            for name in ('capsule_600x900.png', 'wide_920x430.png', 'hero_1920x620.png', 'logo.png', 'icon.png'):
                (art / name).write_bytes(b'PNG')
            userdata = Path(tmp) / 'userdata'
            cfg = userdata / '1234567' / 'config'
            cfg.mkdir(parents=True)
            vdf = cfg / 'shortcuts.vdf'
            vdf.write_bytes(sr.dump_binary_vdf({'shortcuts': {'0': {'AppName': 'Keep Me', 'Exe': '/bin/true', 'StartDir': '/bin'}}}))

            res = sr.register_in_steam(root, steam_userdata_root=userdata, art_dir=art, copy_art=True)
            self.assertEqual(len(res), 1)
            _, appid = res[0]
            backups = list(cfg.glob('shortcuts.vdf.bak.*'))
            self.assertEqual(len(backups), 1)
            data = sr.parse_binary_vdf(vdf.read_bytes())
            self.assertEqual(len(data['shortcuts']), 2)
            grid = cfg / 'grid'
            self.assertTrue((grid / f'{appid}p.png').is_file())
            self.assertTrue((grid / f'{appid}.png').is_file())
            self.assertTrue((grid / f'{appid}_hero.png').is_file())
            self.assertTrue((grid / f'{appid}_logo.png').is_file())
            self.assertTrue((grid / f'{appid}_icon.png').is_file())

    def test_register_respects_no_art(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'install'
            root.mkdir()
            (root / 'Play Engage.sh').write_text('#!/bin/sh\n', encoding='utf-8')
            userdata = Path(tmp) / 'userdata'
            (userdata / '42' / 'config').mkdir(parents=True)
            res = sr.register_in_steam(root, steam_userdata_root=userdata, copy_art=False)
            self.assertEqual(len(res), 1)
            self.assertFalse((userdata / '42' / 'config' / 'grid').exists())


if __name__ == '__main__':
    unittest.main()
