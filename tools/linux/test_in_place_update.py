"""Unit tests for automatic in-place updates and smart DLC detection."""
import json
import struct
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

import app
import engage_build
from install_core import InstallError, Installation, digest


def _write_fake_nso(path: Path, build_id_hex: str, size: int = 0x200):
    hdr = bytearray(max(0x100, size))
    hdr[:4] = b'NSO0'
    struct.pack_into('<II', hdr, 0x14, 0x100, 0x40)
    struct.pack_into('<II', hdr, 0x34, 0x140, 0x40)
    struct.pack_into('<I', hdr, 0x3C, 0x40)
    bid = bytes.fromhex(build_id_hex)
    hdr[0x40:0x40 + len(bid)] = bid
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(hdr))


def _make_valid_existing_install(root: Path, *, gamelib_id: str = engage_build.GAMELIB_ID, dlcs=()):
    root.mkdir(parents=True, exist_ok=True)
    extracted = root / 'extracted'
    _write_fake_nso(extracted / 'exefs/main', '8c08b9719e085f91847b5e0f935d9488')
    _write_fake_nso(extracted / 'exefs/sdk', '56ec24747ec9e7f19b3efb062483a19d1da091a8')
    _write_fake_nso(extracted / 'exefs/subsdk0', 'bffed55ea46c1b48ddeabcacdfbf81bf418125ac')
    (extracted / 'romfs/Data/Managed/Metadata').mkdir(parents=True, exist_ok=True)
    (extracted / 'romfs/Data/StreamingAssets').mkdir(parents=True, exist_ok=True)
    (extracted / 'romfs/Data/data.unity3d').write_bytes(b'unity')
    (extracted / 'romfs/Data/Managed/Metadata/global-metadata.dat').write_bytes(b'meta')
    (extracted / 'engagegame.so').write_bytes(b'existing-so')
    (extracted / 'engagegame.so.id').write_text(gamelib_id + '\n', encoding='ascii')
    for ident in dlcs:
        romfs = extracted / 'dlc' / ident / 'romfs'
        romfs.mkdir(parents=True, exist_ok=True)
        (romfs / 'marker').write_bytes(b'')
    token = 'a' * 32
    old_app = root / 'apps' / ('b' * 64 + '.AppImage')
    old_app.parent.mkdir(parents=True, exist_ok=True)
    old_app.write_bytes(b'old-appimage')
    (root / 'current.json').write_text(json.dumps({
        'format': 1,
        'token': token,
        'app_sha256': 'b' * 64,
        'version': '0.3.7',
    }), encoding='utf-8')
    (root / 'save/save_0').mkdir(parents=True, exist_ok=True)
    (root / 'save/save_0/Auto').write_bytes(b'precious-save')
    return token


class InPlaceUpdateTests(unittest.TestCase):
    def test_installed_and_missing_known_dlcs(self):
        with tempfile.TemporaryDirectory() as td:
            extracted = Path(td) / 'extracted'
            extracted.mkdir()
            self.assertEqual(app.installed_dlc_ids(extracted), set())
            self.assertEqual(app.missing_known_dlcs(extracted), set(app.KNOWN_ENGAGE_DLCS))

            # Wave 1-4 (empty marker file) only
            d1 = extracted / 'dlc/0100a6301214f001/romfs'
            d1.mkdir(parents=True)
            (d1 / 'e0').write_bytes(b'')
            self.assertEqual(app.installed_dlc_ids(extracted), {'0100A6301214F001'})
            self.assertEqual(app.missing_known_dlcs(extracted), {'0100A6301214F002'})

            # Legacy romfs.bin counts too
            d2 = extracted / 'dlc/0100A6301214F002'
            d2.mkdir(parents=True)
            (d2 / 'romfs.bin').write_bytes(b'bin')
            self.assertEqual(app.installed_dlc_ids(extracted), {'0100A6301214F001', '0100A6301214F002'})
            self.assertEqual(app.missing_known_dlcs(extracted), set())

    def test_commit_in_place_preserves_extracted_and_skips_recovery(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / 'install'
            token = _make_valid_existing_install(root, dlcs=('0100A6301214F001', '0100A6301214F002'))
            new_app = Path(td) / 'new.AppImage'
            new_app.write_bytes(b'new-appimage-bytes')

            inst = Installation(root)
            with inst.lock():
                stored = inst.add_app(new_app, digest(new_app))
                entry = inst.commit_in_place(digest(stored), app.VERSION)

            self.assertEqual(entry['token'], token)
            self.assertEqual(entry['version'], app.VERSION)
            self.assertEqual(entry['app_sha256'], digest(new_app))
            manifest = json.loads((root / 'current.json').read_text(encoding='utf-8'))
            self.assertEqual(manifest['app_sha256'], digest(new_app))
            self.assertEqual(list((root / '.recovery').iterdir()), [])
            self.assertEqual((root / 'save/save_0/Auto').read_bytes(), b'precious-save')

            # Reject bad app hash
            with self.assertRaises(InstallError):
                inst.commit_in_place('0' * 64, app.VERSION)

    def test_merge_dlc_in_place_keeps_existing_and_replaces_selected(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            extracted = root / 'extracted'
            old1 = extracted / 'dlc/0100A6301214F001/romfs'
            old1.mkdir(parents=True)
            (old1 / 'e0').write_bytes(b'keep1')
            old2 = extracted / 'dlc/0100A6301214F002/romfs'
            old2.mkdir(parents=True)
            (old2 / 'oldfile').write_bytes(b'stale')

            src_root = root / 'new_dlc/0100A6301214F002/romfs'
            src_root.mkdir(parents=True)
            (src_root / 'h0').write_bytes(b'fresh2')

            app.merge_dlc_in_place(app.validate_dlc(root / 'new_dlc'), extracted)
            self.assertEqual((old1 / 'e0').read_bytes(), b'keep1')
            self.assertEqual((old2 / 'h0').read_bytes(), b'fresh2')
            self.assertFalse((old2 / 'oldfile').exists())

    def test_in_place_update_with_all_dlcs_skips_dump_and_dlc_prompts(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            root = base / 'Engage-Recomp'
            _make_valid_existing_install(root, dlcs=tuple(sorted(app.KNOWN_ENGAGE_DLCS)))
            new_app = base / 'Engage-Recomp-new.AppImage'
            new_app.write_bytes(b'new-appimage')
            args = SimpleNamespace(
                root=root, exefs=None, romfs=None, dlc=None,
                no_dlc=False, cobalt=False, no_cobalt=True,
                noninteractive=False, appimage=new_app, no_shaders=False, force=False,
            )

            with mock.patch.object(app, 'dialog', return_value=SimpleNamespace(returncode=0, stdout=str(root))), \
                 mock.patch.object(app, 'choose', side_effect=AssertionError('choose() must not be called')), \
                 mock.patch.object(app, 'choose_dlc', side_effect=AssertionError('choose_dlc() must not be called')), \
                 mock.patch.object(app, 'missing_code_patches', return_value=[]), \
                 mock.patch.object(app, 'launchers') as mock_launchers, \
                 mock.patch.object(app, 'rebuild_gamelib', side_effect=AssertionError('rebuild must not run when GAMELIB_ID matches')), \
                 mock.patch.object(app, 'prepare_shaders_step', return_value='skipped') as mock_shaders, \
                 mock.patch.object(app.shutil, 'disk_usage', return_value=SimpleNamespace(free=10 * 1024**3)):
                app.install(args)

            mock_launchers.assert_called_once()
            mock_shaders.assert_called_once()
            manifest = json.loads((root / 'current.json').read_text(encoding='utf-8'))
            self.assertEqual(manifest['app_sha256'], digest(new_app))
            self.assertEqual(list((root / '.recovery').iterdir()), [])
            self.assertEqual((root / 'save/save_0/Auto').read_bytes(), b'precious-save')

    def test_in_place_update_with_stale_gamelib_id_rebuilds_without_recopying(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            root = base / 'Engage-Recomp'
            _make_valid_existing_install(root, gamelib_id='engage-031-switch-v2', dlcs=tuple(sorted(app.KNOWN_ENGAGE_DLCS)))
            new_app = base / 'Engage-Recomp-new.AppImage'
            new_app.write_bytes(b'new-appimage-v11')
            args = SimpleNamespace(
                root=root, exefs=None, romfs=None, dlc=None,
                no_dlc=False, cobalt=False, no_cobalt=True,
                noninteractive=True, appimage=new_app, no_shaders=True, force=False,
            )

            def fake_rebuild(inst, interactive=True, launch_after=False):
                (inst.root / 'extracted/engagegame.so').write_bytes(b'rebuilt-so')
                (inst.root / 'extracted/engagegame.so.id').write_text(engage_build.GAMELIB_ID + '\n', encoding='ascii')

            with mock.patch.object(app, 'choose', side_effect=AssertionError('must not ask ExeFS/RomFS')), \
                 mock.patch.object(app, 'choose_dlc', side_effect=AssertionError('must not ask DLC')), \
                 mock.patch.object(app, 'launchers'), \
                 mock.patch.object(app, 'rebuild_gamelib', side_effect=fake_rebuild) as mock_rebuild, \
                 mock.patch.object(app.shutil, 'disk_usage', return_value=SimpleNamespace(free=10 * 1024**3)):
                app.install(args)

            mock_rebuild.assert_called_once()
            self.assertEqual((root / 'extracted/engagegame.so').read_bytes(), b'rebuilt-so')
            self.assertEqual(list((root / '.recovery').iterdir()), [])

    def test_in_place_update_with_missing_dlc_prompts_and_merges(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            root = base / 'Engage-Recomp'
            _make_valid_existing_install(root, dlcs=('0100A6301214F001',))
            dlc_src = base / 'dlc_dump'
            (dlc_src / '0100A6301214F002/romfs').mkdir(parents=True)
            (dlc_src / '0100A6301214F002/romfs/h0').write_bytes(b'dlc2-data')
            new_app = base / 'Engage-Recomp-new.AppImage'
            new_app.write_bytes(b'new-appimage-dlc')
            args = SimpleNamespace(
                root=root, exefs=None, romfs=None, dlc=None,
                no_dlc=False, cobalt=False, no_cobalt=True,
                noninteractive=False, appimage=new_app, no_shaders=True, force=False,
            )

            with mock.patch.object(app, 'dialog', return_value=SimpleNamespace(returncode=0, stdout=str(root))), \
                 mock.patch.object(app, 'choose', side_effect=AssertionError('must not ask ExeFS/RomFS')), \
                 mock.patch.object(app, 'choose_dlc', return_value=dlc_src) as mock_dlc, \
                 mock.patch.object(app, 'missing_code_patches', return_value=[]), \
                 mock.patch.object(app, 'launchers'), \
                 mock.patch.object(app, 'rebuild_gamelib', side_effect=AssertionError('must not rebuild')), \
                 mock.patch.object(app.shutil, 'disk_usage', return_value=SimpleNamespace(free=10 * 1024**3)):
                app.install(args)

            mock_dlc.assert_called_once()
            self.assertEqual((root / 'extracted/dlc/0100A6301214F001/romfs/marker').read_bytes(), b'')
            self.assertEqual((root / 'extracted/dlc/0100A6301214F002/romfs/h0').read_bytes(), b'dlc2-data')

    def test_in_place_cancel_dlc_before_mutation(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            root = base / 'Engage-Recomp'
            _make_valid_existing_install(root, dlcs=())
            before_manifest = (root / 'current.json').read_text(encoding='utf-8')
            new_app = base / 'Engage-Recomp-new.AppImage'
            new_app.write_bytes(b'new-appimage')
            args = SimpleNamespace(
                root=root, exefs=None, romfs=None, dlc=None,
                no_dlc=False, cobalt=False, no_cobalt=True,
                noninteractive=False, appimage=new_app, no_shaders=True, force=False,
            )

            with mock.patch.object(app, 'dialog', return_value=SimpleNamespace(returncode=0, stdout=str(root))), \
                 mock.patch.object(app, 'choose_dlc', side_effect=KeyboardInterrupt):
                with self.assertRaises(KeyboardInterrupt):
                    app.install(args)

            self.assertEqual((root / 'current.json').read_text(encoding='utf-8'), before_manifest)
            self.assertFalse((root / 'apps' / (digest(new_app) + '.AppImage')).exists())

    def test_corrupt_existing_install_falls_back_to_prompting_dump(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            root = base / 'Engage-Recomp'
            _make_valid_existing_install(root, dlcs=())
            (root / 'extracted/romfs/Data/data.unity3d').unlink()
            self.assertFalse(app.can_update_in_place(root))

            args = SimpleNamespace(
                root=root, exefs=None, romfs=None, dlc=None,
                no_dlc=True, cobalt=False, no_cobalt=True,
                noninteractive=False, appimage=None, no_shaders=True, force=False,
            )
            with mock.patch.object(app, 'dialog', return_value=SimpleNamespace(returncode=0, stdout=str(root))), \
                 mock.patch.object(app, 'choose', side_effect=KeyboardInterrupt) as mock_choose:
                with self.assertRaises(KeyboardInterrupt):
                    app.install(args)
            mock_choose.assert_called_once()

    def test_launchers_use_fire_emblem_display_name(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            home = base / 'home'
            root = base / 'Engage-Recomp'
            bundle = base / 'bundle'
            home.mkdir()
            root.mkdir()
            bundle.mkdir()
            (bundle / 'icon.png').write_bytes(b'PNG')
            appimage = root / 'apps/fake.AppImage'
            appimage.parent.mkdir(parents=True)
            appimage.write_bytes(b'app')

            with mock.patch.object(app, 'BUNDLE', bundle), \
                 mock.patch.object(app.Path, 'home', return_value=home):
                app.launchers(root, appimage)

            desktop = (root / 'Engage-Recomp.desktop').read_text(encoding='utf-8')
            registered = (home / '.local/share/applications/engage-recomp.desktop').read_text(encoding='utf-8')
            self.assertTrue((root / 'Engage-Recomp.sh').is_file())
            self.assertIn('Name=Fire Emblem: Engage Recomp\n', desktop)
            self.assertIn('Engage-Recomp.sh', desktop)
            self.assertIn('Name=Fire Emblem: Engage Recomp\n', registered)
            self.assertIn('StartupWMClass=engage-recomp\n', registered)


if __name__ == '__main__':
    unittest.main()
