"""Unit tests for unpacked AppImage support, RecompLauncher --prepare, and smart shader cache."""
import argparse
import io
import json
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

LINUX_DIR = Path(__file__).resolve().parent
if str(LINUX_DIR) not in sys.path:
    sys.path.insert(0, str(LINUX_DIR))

import app


class UnpackedAppImageAndSmartShadersTests(unittest.TestCase):
    def _make_fake_appdir(self, path: Path):
        (path / 'usr/bin').mkdir(parents=True, exist_ok=True)
        (path / 'usr/share/engage').mkdir(parents=True, exist_ok=True)
        (path / 'AppRun').write_text('#!/bin/sh\n')
        (path / 'AppRun').chmod(0o755)
        (path / 'usr/bin/engage-recomp').write_bytes(b'BIN')
        (path / 'usr/bin/icon.png').write_bytes(b'PNG')
        (path / 'usr/share/engage/app.py').write_text('# app\n')
        (path / 'usr/share/engage/engage_build.py').write_text('# build\n')
        return path

    def test_resolve_source_app_prefers_appimage_else_appdir(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            appdir = self._make_fake_appdir(base / 'squashfs-root')
            args = argparse.Namespace(appimage=None)
            with mock.patch.dict(os.environ, {'APPIMAGE': '', 'APPDIR': str(appdir)}, clear=False):
                img, found_dir = app._resolve_source_app(args)
            self.assertIsNone(img)
            self.assertEqual(found_dir, appdir.resolve())

            packed = base / 'Engage.AppImage'
            packed.write_bytes(b'APP')
            with mock.patch.dict(os.environ, {'APPIMAGE': str(packed), 'APPDIR': str(appdir)}, clear=False):
                img, found_dir = app._resolve_source_app(args)
            self.assertEqual(img, packed.resolve())
            self.assertIsNone(found_dir)

    def test_launchers_unpacked_points_to_runtime_apprun(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = base / 'Engage With Spaces'
            root.mkdir()
            bundle = base / 'bundle'
            bundle.mkdir()
            (bundle / 'icon.png').write_bytes(b'PNG')
            fake_home = base / 'home'
            fake_home.mkdir()
            with (mock.patch.object(app, 'BUNDLE', bundle),
                  mock.patch.object(app.Path, 'home', return_value=fake_home)):
                app.launchers(root, None)
            sh_text = (root / 'Engage-Recomp.sh').read_text(encoding='utf-8')
            self.assertIn('runtime/AppRun', sh_text)
            self.assertIn('--play', sh_text)
            self.assertIn(root.name, sh_text)

    def test_prepare_wrong_input_and_already_built(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            data = base / 'recompdata'
            args = argparse.Namespace(root=data, game='', force=False)
            buf = io.StringIO()
            with (mock.patch.dict(os.environ, {'RECOMPLAUNCHER': '1', 'RECOMPLAUNCHER_DATA': str(data)}),
                  redirect_stdout(buf)):
                with self.assertRaises(SystemExit) as cm:
                    app.prepare(args)
            self.assertEqual(cm.exception.code, 1)
            self.assertIn('wrong-input game', buf.getvalue())
            self.assertFalse((data / 'apps').exists())

            # Simulate completed compatible build.
            (data / 'extracted/exefs').mkdir(parents=True)
            (data / 'extracted/romfs').mkdir(parents=True)
            (data / 'extracted/engagegame.so').write_bytes(b'SO')
            (data / 'current.json').write_text(json.dumps({'format': 1, 'token': 'a' * 32, 'app_sha256': None, 'version': '1.0.0'}))
            buf2 = io.StringIO()
            with (mock.patch.dict(os.environ, {'RECOMPLAUNCHER': '1', 'RECOMPLAUNCHER_DATA': str(data)}),
                  mock.patch.object(app, 'can_update_in_place', return_value=True),
                  mock.patch.object(app, 'reusable_gamelib', return_value=True),
                  redirect_stdout(buf2)):
                app.prepare(args)
            self.assertIn('progress 1 Already built', buf2.getvalue())
            self.assertTrue((data / app.BUILD_MARKER).is_file())

    def test_smart_shader_prep_uses_translator_id_and_toggle(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache = root / 'cache'
            (cache / 'xlat').mkdir(parents=True)
            (cache / 'spirv').mkdir(parents=True)
            (cache / 'warm.bin').write_bytes(b'w')
            vk_hdr = struct.pack('<4I', 32, 1, 0x1002, 0x163f) + b'\xaa' * 16
            (cache / 'vk_pipelines.bin').write_bytes(vk_hdr)
            vk_uuid = app.read_vk_pipeline_uuid(cache)
            (cache / 'prepare-meta.json').write_text(json.dumps({
                'format': 1,
                'status': 'complete',
                'app_sha256': 'old-app',
                'bin_sha256': 'old-bin',
                'translator_id': 'tid-1234',
                'vk_pipeline_uuid': vk_uuid,
            }))
            with mock.patch.dict(os.environ, {'ENGAGE_SMART_SHADERS': '1'}):
                self.assertTrue(app.is_shader_prep_current(root, 'new-app', 'new-bin', 'tid-1234'))
                self.assertFalse(app.is_shader_prep_current(root, 'new-app', 'new-bin', 'tid-9999'))
            with mock.patch.dict(os.environ, {'ENGAGE_SMART_SHADERS': '0'}):
                self.assertFalse(app.is_shader_prep_current(root, 'new-app', 'new-bin', 'tid-1234'))


if __name__ == '__main__':
    unittest.main()
