"""Tests for Cobalt modlib discovery, coverage detection, build_modlib, and 1-click rebuild flow."""
from pathlib import Path
from types import SimpleNamespace
from unittest import mock
import json
import os
import struct
import sys
import tempfile
import unittest
import zipfile

LINUX_DIR = Path(__file__).resolve().parent
TOOLS_DIR = LINUX_DIR.parent
for d in (LINUX_DIR, TOOLS_DIR):
    if str(d) not in sys.path:
        sys.path.insert(0, str(d))

import app  # noqa: E402
import engage_build  # noqa: E402
import modlib_gen  # noqa: E402
from install_core import Installation  # noqa: E402


def _fake_nso(bid_byte: int, text_size: int = 0x500000) -> bytes:
    hdr = bytearray(0x100)
    hdr[0:4] = b'NSO0'
    # text_mem_off=0, text_size=text_size; data_mem_off=text_size, data_size=0x1000
    struct.pack_into('<III', hdr, 0x10, 0x100, 0, text_size)
    struct.pack_into('<III', hdr, 0x20, 0x100, text_size, 0x1000)
    struct.pack_into('<III', hdr, 0x30, 0x100, text_size + 0x1000, 0x1000)
    for i in range(20):
        hdr[0x40 + i] = (bid_byte + i) & 0xFF
    return bytes(hdr)


def _fake_nro(bid_byte: int) -> bytes:
    hdr = bytearray(0x80)
    hdr[0x10:0x14] = b'NRO0'
    for i in range(32):
        hdr[0x40 + i] = (bid_byte + i) & 0xFF
    return bytes(hdr)


class CobaltModlibTests(unittest.TestCase):
    def test_discover_modules_folders_zips_disabled_and_dedup(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            mods = root / 'mods'
            staging = root / 'staging'
            (mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs').mkdir(parents=True)
            (mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9').write_bytes(_fake_nso(0xA0))
            (mods / 'ModA/plugins').mkdir(parents=True)
            (mods / 'ModA/plugins/liba.nro').write_bytes(_fake_nro(0x10))
            # Duplicate build_id in another folder should be deduplicated
            (mods / 'ModADup').mkdir(parents=True)
            (mods / 'ModADup/liba_copy.nro').write_bytes(_fake_nro(0x10))
            # Disabled folder must be ignored
            (mods / '.Disabled/plugins').mkdir(parents=True)
            (mods / '.Disabled/plugins/liboff.nro').write_bytes(_fake_nro(0x30))
            # Zip mod containing a plugin
            with zipfile.ZipFile(mods / 'ZippedMod.zip', 'w') as zf:
                zf.writestr('plugins/libzip.nro', _fake_nro(0x50))
                zf.writestr('__MACOSX/._libzip.nro', _fake_nro(0x60))

            found = modlib_gen.discover_modules(mods, staging)
            self.assertEqual([m['name'] for m in found], ['subsdk9', 'liba', 'libzip'])
            self.assertEqual(found[0]['base'], modlib_gen.COBALT_BASE)
            self.assertEqual(found[1]['base'], modlib_gen.PLUGIN_BASE_START)
            self.assertEqual(found[2]['base'], modlib_gen.PLUGIN_BASE_START + modlib_gen.PLUGIN_BASE_STRIDE)
            self.assertTrue(Path(found[2]['path']).is_file())

    def test_parse_cobalt_needs(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'cobalt-needs.txt'
            p.write_text(
                '# comment\n'
                'hook 0040bc00\n'
                'hook 0x00123450\n'
                'inline 00234564\n'
                'patch 00300000 52800020\n'
                'patch 00300000 d503201f\n'
                'garbage line\n',
                encoding='utf-8',
            )
            hooks, inlines, patches = modlib_gen.parse_cobalt_needs(p)
            self.assertEqual(hooks, {0x40bc00, 0x123450})
            self.assertEqual(inlines, {0x234564})
            self.assertEqual(set(patches[0x300000]), {0x52800020, 0xD503201F})

    def test_missing_code_patches_checks_cobalt_plugins_zips_and_needs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            extracted = root / 'extracted'
            (extracted / 'exefs').mkdir(parents=True)
            main_nso = extracted / 'exefs/main'
            main_nso.write_bytes(_fake_nso(0x8C, text_size=0x600000))
            gamelib = extracted / engage_build.GAME_LIBRARY
            gamelib.write_bytes(b'\x7fELF')
            gamelib.with_name(gamelib.name + '.id').write_text(engage_build.GAMELIB_ID + '\n')

            mods = root / 'mods'
            (mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs').mkdir(parents=True)
            cobalt_bytes = _fake_nso(0xA0)
            (mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9').write_bytes(cobalt_bytes)
            nro_a = _fake_nro(0x10)
            (mods / 'ModA/plugins').mkdir(parents=True)
            (mods / 'ModA/plugins/liba.nro').write_bytes(nro_a)
            nro_z = _fake_nro(0x50)
            with zipfile.ZipFile(mods / 'ZipMod.zip', 'w') as zf:
                zf.writestr('plugins/libzip.nro', nro_z)

            needs = root / 'cobalt-needs.txt'
            needs.write_text('hook 0040bc00\nhook 00100000\ninline 00200004\npatch 00300000 52800020\n')

            # Nothing compiled yet -> everything reported missing
            miss = engage_build.missing_code_patches(gamelib, main_nso, None, mods, cobalt_needs=needs)
            self.assertIn('Cobalt', miss)
            self.assertIn('Cobalt il2cpp_init hook', miss)
            self.assertIn('plugin liba.nro', miss)
            self.assertIn('plugin libzip.nro', miss)
            self.assertIn('Cobalt hooks', miss)
            self.assertIn('Cobalt inline hooks', miss)
            self.assertIn('Cobalt code patches', miss)

            # Populate the platform's mod library and the build sidecars.
            modslib = extracted / engage_build.MOD_LIBRARY
            modslib.write_bytes(b'\x7fELF')
            modslib.with_name(modslib.name + '.id').write_text(engage_build.GAMELIB_ID + '\n')
            cbid = modlib_gen._nso_build_id_bytes(cobalt_bytes)
            abid = modlib_gen._nro_build_id_bytes(nro_a)
            zbid = modlib_gen._nro_build_id_bytes(nro_z)
            modslib.with_name(modslib.name + '.manifest').write_text(json.dumps({
                'modules': [
                    {'name': 'subsdk9', 'build_id': cbid},
                    {'name': 'liba.nro', 'build_id': abid},
                    {'name': 'libzip.nro', 'build_id': zbid},
                ]
            }))
            gamelib.with_name(gamelib.name + '.hooks').write_text('0040bc00\nindirect 00100000\n')
            gamelib.with_name(gamelib.name + '.inline_hooks').write_text('00200004\n')
            gamelib.with_name(gamelib.name + '.cheats').write_text('00300000 52800020\n')

            miss2 = engage_build.missing_code_patches(gamelib, main_nso, None, mods, cobalt_needs=needs)
            self.assertEqual(miss2, [])

    def test_rebuild_worker_runs_modlib_bootstrap_probe_and_incremental_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'inst'
            extracted = root / 'extracted'
            (extracted / 'exefs').mkdir(parents=True)
            (extracted / 'exefs/main').write_bytes(_fake_nso(0x8C))
            (extracted / 'engagegame.so').write_bytes(b'\x7fELF-old')
            (extracted / 'engagegame.so.id').write_text(engage_build.GAMELIB_ID + '\n')
            mods = root / 'mods'
            (mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs').mkdir(parents=True)
            (mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9').write_bytes(_fake_nso(0xA0))
            (root / 'cache').mkdir(parents=True)

            inst = Installation(root)
            calls = []

            def fake_build_modlib(bundle, ws, mods_path):
                calls.append(('modlib', mods_path))
                ws.mkdir(parents=True, exist_ok=True)
                out = ws / 'engagemods.so'
                out.write_bytes(b'\x7fELF-modlib')
                out.with_suffix('.so.id').write_text(engage_build.GAMELIB_ID + '\n')
                out.with_suffix('.so.manifest').write_text('{"modules":[{"name":"subsdk9"}]}')
                return out

            def fake_build(bundle, ws, exefs, **kwargs):
                calls.append(('build', kwargs.get('cobalt_needs')))
                ws.mkdir(parents=True, exist_ok=True)
                out = ws / 'engagegame.so'
                out.write_bytes(b'\x7fELF-new')
                out.with_suffix('.so.id').write_text(engage_build.GAMELIB_ID + '\n')
                if kwargs.get('cobalt_needs') is not None:
                    out.with_suffix('.so.hooks').write_text('0040bc00\n00123400\n')
                    out.with_suffix('.so.inline_hooks').write_text('00234564\n')
                else:
                    out.with_suffix('.so.hooks').write_text('0040bc00\n')
                return out

            def fake_probe(installation, bundle=None):
                calls.append(('probe', installation.root))
                (installation.root / 'cache/cobalt-needs.txt').write_text('hook 00123400\ninline 00234564\n')
                return True

            with mock.patch.object(app, 'build_modlib', side_effect=fake_build_modlib), \
                 mock.patch.object(app, 'build', side_effect=fake_build), \
                 mock.patch.object(app, '_probe_cobalt_needs', side_effect=fake_probe), \
                 mock.patch.object(app, 'save_incremental_cache'):
                app._run_rebuild_worker(inst)

            # Sequence: build_modlib -> bootstrap build (40bc00 missing) -> headless probe -> final build with needs
            self.assertEqual([c[0] for c in calls], ['modlib', 'build', 'probe', 'build'])
            self.assertIsNone(calls[1][1])
            self.assertEqual(calls[3][1], root / 'cache/cobalt-needs.txt')
            self.assertTrue((extracted / 'engagemods.so').is_file())
            self.assertTrue((extracted / 'engagemods.so.manifest').is_file())
            self.assertIn('00123400', (extracted / 'engagegame.so.hooks').read_text())
            self.assertIn('00234564', (extracted / 'engagegame.so.inline_hooks').read_text())

    def test_updater_worker_reuses_gamelib_and_modlib_without_rebuilding(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exefs = root / 'src_exefs'
            romfs = root / 'src_romfs'
            exefs.mkdir()
            romfs.mkdir()
            (exefs / 'main').write_bytes(_fake_nso(0x8C))
            (romfs / 'dummy.txt').write_text('ok')

            old_ext = root / 'old_extracted'
            old_ext.mkdir()
            (old_ext / 'engagegame.so').write_bytes(b'\x7fELF-game-v037')
            (old_ext / 'engagegame.so.id').write_text(engage_build.GAMELIB_ID + '\n')
            (old_ext / 'engagegame.so.hooks').write_text('40bc00\n')
            (old_ext / 'engagegame.so.inline_hooks').write_text('2b50e98\n')
            (old_ext / 'engagegame.so.cheats').write_text('1baf960 321303e1\n')
            (old_ext / 'engagemods.so').write_bytes(b'\x7fELF-mods-v037')
            (old_ext / 'engagemods.so.id').write_text(engage_build.GAMELIB_ID + '\n')
            (old_ext / 'engagemods.so.manifest').write_text('{"modules":[{"name":"subsdk9"}]}')

            ws = root / 'worker_ws'
            (ws / 'data/extracted').mkdir(parents=True)
            argv = [
                'app.py', '--worker', str(ws),
                '--exefs', str(exefs), '--romfs', str(romfs),
                '--reuse-gamelib', str(old_ext / 'engagegame.so'),
            ]
            with mock.patch.object(sys, 'argv', argv), \
                 mock.patch.object(app, 'build', side_effect=AssertionError('must not full-rebuild')), \
                 mock.patch.object(app, 'build_modlib', side_effect=AssertionError('must not rebuild modlib')):
                app.main()

            staged = ws / 'data/extracted'
            self.assertEqual((staged / 'engagegame.so').read_bytes(), b'\x7fELF-game-v037')
            self.assertEqual((staged / 'engagegame.so.hooks').read_text(), '40bc00\n')
            self.assertEqual((staged / 'engagegame.so.inline_hooks').read_text(), '2b50e98\n')
            self.assertEqual((staged / 'engagegame.so.cheats').read_text(), '1baf960 321303e1\n')
            self.assertEqual((staged / 'engagemods.so').read_bytes(), b'\x7fELF-mods-v037')
            self.assertEqual((staged / 'engagemods.so.manifest').read_text(), '{"modules":[{"name":"subsdk9"}]}')

    def test_install_cobalt_from_zip_extracts_only_required_files_and_replaces_disabled(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            mods = root / 'mods'
            # Pre-existing disabled Cobalt folder must be replaced cleanly without duplicates
            old_sub = mods / '.Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9'
            old_sub.parent.mkdir(parents=True)
            old_sub.write_bytes(_fake_nso(0x01))

            zpath = root / 'release.zip'
            new_subsdk = _fake_nso(0xB0)
            lut_bytes = b'LUTDATA1234567890'
            with zipfile.ZipFile(zpath, 'w') as zf:
                zf.writestr('atmosphere/contents/0100A6301214E000/exefs/subsdk9', new_subsdk)
                zf.writestr('atmosphere/contents/0100A6301214E000/exefs/main.npdm', b'META-UNUSED')
                zf.writestr('engage/cobalt/cache.lut', lut_bytes)
                zf.writestr('extra/readme.txt', b'unused')
                zf.writestr('../evil.txt', b'traversal')

            installed = app.install_cobalt_from_zip(zpath, mods)
            self.assertEqual(installed, mods / 'Cobalt')
            self.assertFalse((mods / '.Cobalt').exists())
            files = sorted(p.relative_to(installed).as_posix() for p in installed.rglob('*') if p.is_file())
            self.assertEqual(files, [
                'atmosphere/contents/0100A6301214E000/exefs/subsdk9',
                'engage/cobalt/cache.lut',
            ])
            self.assertEqual((installed / 'atmosphere/contents/0100A6301214E000/exefs/subsdk9').read_bytes(), new_subsdk)
            self.assertEqual((installed / 'engage/cobalt/cache.lut').read_bytes(), lut_bytes)
            self.assertFalse((installed / 'atmosphere/contents/0100A6301214E000/exefs/main.npdm').exists())
            self.assertFalse((root / 'evil.txt').exists())

    def test_install_cobalt_from_zip_rejects_invalid_and_preserves_previous(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            mods = root / 'mods'
            prev_sub = mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9'
            prev_sub.parent.mkdir(parents=True)
            orig = _fake_nso(0x42)
            prev_sub.write_bytes(orig)

            # Bad NSO magic
            bad_zip = root / 'bad_nso.zip'
            with zipfile.ZipFile(bad_zip, 'w') as zf:
                zf.writestr('atmosphere/contents/0100A6301214E000/exefs/subsdk9', b'NOT_NSO' * 20)
                zf.writestr('engage/cobalt/cache.lut', b'lut')
            with self.assertRaises(ValueError):
                app.install_cobalt_from_zip(bad_zip, mods)
            self.assertEqual(prev_sub.read_bytes(), orig)

            # Missing cache.lut
            missing_lut = root / 'missing_lut.zip'
            with zipfile.ZipFile(missing_lut, 'w') as zf:
                zf.writestr('atmosphere/contents/0100A6301214E000/exefs/subsdk9', _fake_nso(0x43))
            with self.assertRaises(ValueError):
                app.install_cobalt_from_zip(missing_lut, mods)
            self.assertEqual(prev_sub.read_bytes(), orig)

    def test_fetch_and_download_cobalt_release_validation(self):
        import io

        class _FakeResp(io.BytesIO):
            def __init__(self, payload: bytes, url: str):
                super().__init__(payload)
                self._url = url
            def geturl(self):
                return self._url
            def __enter__(self):
                return self
            def __exit__(self, *a):
                self.close()

        release_json = json.dumps({
            'tag_name': 'v1.31.0',
            'assets': [
                {'name': 'notes.txt', 'browser_download_url': 'https://github.com/Raytwo/Cobalt/releases/download/v1.31.0/notes.txt'},
                {'name': 'release.zip', 'browser_download_url': 'https://github.com/Raytwo/Cobalt/releases/download/v1.31.0/release.zip'},
            ],
        }).encode('utf-8')

        zip_buf = io.BytesIO()
        with zipfile.ZipFile(zip_buf, 'w') as zf:
            zf.writestr('atmosphere/contents/0100A6301214E000/exefs/subsdk9', _fake_nso(0xCC))
            zf.writestr('atmosphere/contents/0100A6301214E000/exefs/main.npdm', b'unused')
            zf.writestr('engage/cobalt/cache.lut', b'cache-lut-data')
        zip_bytes = zip_buf.getvalue()

        def fake_urlopen(req, timeout=30.0):
            url = req.full_url
            if 'api.github.com' in url:
                return _FakeResp(release_json, url)
            return _FakeResp(zip_bytes, 'https://objects.githubusercontent.com/cobalt/release.zip')

        with tempfile.TemporaryDirectory() as tmp:
            mods = Path(tmp) / 'mods'
            with mock.patch.object(app.urllib.request, 'urlopen', side_effect=fake_urlopen):
                tag, installed = app.download_and_install_cobalt(mods)
            self.assertEqual(tag, 'v1.31.0')
            self.assertEqual(installed, mods / 'Cobalt')
            self.assertTrue((installed / 'atmosphere/contents/0100A6301214E000/exefs/subsdk9').is_file())
            self.assertTrue((installed / 'engage/cobalt/cache.lut').is_file())
            self.assertTrue((installed / app.COBALT_META_FILE).is_file())
            self.assertEqual(app.installed_cobalt_tag(installed), 'v1.31.0')
            self.assertFalse((installed / 'atmosphere/contents/0100A6301214E000/exefs/main.npdm').exists())

            # Modifying subsdk9 invalidates the recorded metadata tag
            (installed / 'atmosphere/contents/0100A6301214E000/exefs/subsdk9').write_bytes(_fake_nso(0xCD))
            self.assertIsNone(app.installed_cobalt_tag(installed))

        # Untrusted host must be rejected
        bad_json = json.dumps({
            'tag_name': 'v9.9.9',
            'assets': [{'name': 'release.zip', 'browser_download_url': 'https://evil.example.com/release.zip'}],
        }).encode('utf-8')
        with mock.patch.object(app.urllib.request, 'urlopen', return_value=_FakeResp(bad_json, app.COBALT_RELEASE_API)):
            with self.assertRaises(ValueError):
                app.fetch_cobalt_release_url()

    def test_choose_cobalt_skips_prompt_when_up_to_date_or_offline_and_prompts_on_update(self):
        import hashlib
        import io
        import urllib.error

        class _FakeResp(io.BytesIO):
            def __init__(self, payload: bytes, url: str):
                super().__init__(payload)
                self._url = url
            def geturl(self):
                return self._url
            def __enter__(self):
                return self
            def __exit__(self, *a):
                self.close()

        with tempfile.TemporaryDirectory() as tmp:
            mods = Path(tmp) / 'mods'
            subsdk = mods / 'Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9'
            subsdk.parent.mkdir(parents=True)
            subsdk_bytes = _fake_nso(0xAA)
            subsdk.write_bytes(subsdk_bytes)
            subsdk_hash = hashlib.sha256(subsdk_bytes).hexdigest()

            # 1) Known pre-0.3.11 subsdk9 hash (without .cobalt-release.json) matching latest tag skips dialog
            latest_v131 = json.dumps({
                'tag_name': 'v1.31.0',
                'assets': [{'name': 'release.zip', 'browser_download_url': 'https://github.com/Raytwo/Cobalt/releases/download/v1.31.0/release.zip'}],
            }).encode('utf-8')
            with mock.patch.dict(app.KNOWN_COBALT_SUBSDK9_TAGS, {subsdk_hash: 'v1.31.0'}, clear=True), \
                 mock.patch.object(app.urllib.request, 'urlopen', return_value=_FakeResp(latest_v131, app.COBALT_RELEASE_API)), \
                 mock.patch.object(app, 'dialog', side_effect=AssertionError('must not prompt when already on v1.31.0')):
                self.assertFalse(app.choose_cobalt(mods))

            # 2) Matching .cobalt-release.json tag skips dialog
            (mods / 'Cobalt' / app.COBALT_META_FILE).write_text(
                json.dumps({'tag': 'v1.31.0', 'subsdk9_sha256': subsdk_hash}),
                encoding='utf-8',
            )
            with mock.patch.object(app.urllib.request, 'urlopen', return_value=_FakeResp(latest_v131, app.COBALT_RELEASE_API)), \
                 mock.patch.object(app, 'dialog', side_effect=AssertionError('must not prompt when metadata matches latest')):
                self.assertFalse(app.choose_cobalt(mods))

            # 3) Newer release on GitHub prompts with both current and latest versions
            latest_v132 = json.dumps({
                'tag_name': 'v1.32.0',
                'assets': [{'name': 'release.zip', 'browser_download_url': 'https://github.com/Raytwo/Cobalt/releases/download/v1.32.0/release.zip'}],
            }).encode('utf-8')
            with mock.patch.object(app.urllib.request, 'urlopen', return_value=_FakeResp(latest_v132, app.COBALT_RELEASE_API)), \
                 mock.patch.object(app, 'dialog', return_value=SimpleNamespace(returncode=0)) as mock_dialog:
                self.assertTrue(app.choose_cobalt(mods))
            mock_dialog.assert_called_once()
            prompt_text = mock_dialog.call_args.args[1]
            self.assertIn('v1.31.0', prompt_text)
            self.assertIn('v1.32.0', prompt_text)

            # 4) Network failure keeps existing Cobalt silently without prompting
            with mock.patch.object(app.urllib.request, 'urlopen', side_effect=urllib.error.URLError('offline')), \
                 mock.patch.object(app, 'dialog', side_effect=AssertionError('must not prompt when offline')):
                self.assertFalse(app.choose_cobalt(mods))


if __name__ == '__main__':
    unittest.main()
