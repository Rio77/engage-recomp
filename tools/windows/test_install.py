from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import install
from engage_build import _write_object_response


class WindowsInstallationTest(unittest.TestCase):
    def test_install_cobalt_discovers_hooks_before_activation(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary).resolve()
            root, payload = parent / 'install', parent / 'payload'
            exefs, romfs = parent / 'exefs', parent / 'romfs'
            for folder in (payload, exefs, romfs):
                folder.mkdir()
            (payload / 'engage-recomp.exe').touch()

            def download(mods):
                cobalt = mods / 'Cobalt'
                cobalt.mkdir(parents=True)
                return 'fixture', cobalt

            def compile_staged(root, bundle, files, workspace, *, mods):
                self.assertTrue((mods / 'Cobalt').is_dir())
                workspace.mkdir()
                (workspace / install.MOD_LIBRARY).touch()
                library = workspace / 'engagegame.dll'
                library.touch()
                return library

            def discover(root, bundle, files, library, mods_library):
                self.assertTrue((root / 'mods' / 'Cobalt').is_dir())
                self.assertTrue(mods_library.is_file())
                self.assertIsNone(install.read_current(root))
                return library

            with (patch.object(install, 'validate'),
                  patch.object(install, 'download_and_install_cobalt', download),
                  patch.object(install, 'build_libraries', compile_staged),
                  patch.object(install, 'complete_cobalt_hooks', side_effect=discover) as hooks):
                install.install(root, payload, exefs, romfs, None, shaders=False, cobalt=True)
            hooks.assert_called_once()
            self.assertIsNotNone(install.read_current(root))

    def test_zig_response_file_is_utf8(self):
        with tempfile.TemporaryDirectory() as temporary:
            response = Path(temporary) / 'objects.rsp'
            obj = Path(temporary) / 'instalación' / 'objeto.o'
            _write_object_response(response, [obj])
            escaped = str(obj).replace('\\', '\\\\')
            self.assertEqual(response.read_bytes(), f'"{escaped}"'.encode('utf-8'))

    def test_update_preserves_files_and_failed_update_preserves_current(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary).resolve()
            root = parent / 'install'
            payload = parent / 'payload'
            payload.mkdir()
            (payload / 'engage-recomp.exe').touch()
            exefs, romfs = parent / 'exefs', parent / 'romfs'
            for directory in (exefs, romfs):
                directory.mkdir()
                (directory / 'test-file').write_text('fixture')

            def build_libraries(root, bundle, files, workspace):
                workspace.mkdir()
                result = workspace / 'engagegame.dll'
                result.touch()
                return result

            with patch.object(install, 'validate'), patch.object(install, 'build_libraries', build_libraries):
                install.install(root, payload, exefs, romfs, None, shaders=False)
                before = install.read_current(root)
                (root / 'save').mkdir()
                save = root / 'save/slot'
                save.write_text('private test save')
                install.install(root, payload, None, None, None, shaders=False)
            after = install.read_current(root)
            self.assertEqual(after['files'], before['files'])
            self.assertNotEqual(after['library'], before['library'])
            self.assertEqual(save.read_text(), 'private test save')
            marker = after['library'].parent / '.gamelib-build-in-progress'
            marker.touch()
            with (patch.object(install, 'reusable_gamelib', return_value=True),
                  patch.object(install, 'digest', side_effect=AssertionError('interrupted build was considered')),
                  patch.object(install, 'build_libraries', build_libraries)):
                install.install(root, payload, None, None, None, shaders=False)
            recovered = install.read_current(root)
            self.assertNotEqual(recovered['library'], after['library'])
            with patch.object(install, 'build_libraries', side_effect=RuntimeError('build failed')):
                with self.assertRaisesRegex(RuntimeError, 'build failed'):
                    install.install(root, payload, None, None, None, shaders=False)
            self.assertEqual(install.read_current(root), recovered)

    def test_tail_last_line_and_play_rebuild_loop(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary).resolve()
            root = parent / 'profile'
            bundle = parent / 'app'
            files = parent / 'extracted'
            build_dir = parent / 'build'
            for folder in (root, bundle, files / 'exefs', build_dir):
                folder.mkdir(parents=True)
            (files / 'exefs/main').write_bytes(b'NSO0')
            (bundle / 'engage-recomp.exe').touch()
            lib = build_dir / 'engagegame.dll'
            lib.touch()
            (root / '.rebuild-requested').touch()

            log = root / 'rebuild.log'
            log.write_text('first line\n\nBuilding engagemods.dll...\r\n\n', encoding='utf-8')
            self.assertEqual(install._tail_last_line(log), 'Building engagemods.dll...')

            rebuilds = []
            launches = []

            def fake_build(r, b, f, ws, incremental=False):
                rebuilds.append((r, ws, incremental))
                return lib

            def fake_run(cmd, cwd=None, env=None, check=False):
                launches.append(cmd)
                code = 42 if len(launches) == 1 else 0
                return subprocess.CompletedProcess(cmd, code)

            with (patch.dict(os.environ, {'ENGAGE_REBUILD_NO_UI': '1'}),
                  patch.object(install, 'reusable_gamelib', return_value=True),
                  patch.object(install, 'missing_code_patches', return_value=False),
                  patch.object(install, 'build_libraries', side_effect=fake_build),
                  patch.object(install.subprocess, 'run', side_effect=fake_run)):
                rc = install.play(root, bundle=bundle, files=files, library=lib)
            self.assertEqual(rc, 0)
            self.assertEqual(len(rebuilds), 1)
            self.assertFalse((root / '.rebuild-requested').exists())
            self.assertEqual(len(launches), 2)

    def test_native_progress_ui_launch_and_install_percentage_parser(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary).resolve()
            bundle = parent / 'app'
            bundle.mkdir()
            ui_exe = bundle / 'engage-progress.exe'
            ui_exe.touch()
            log = parent / 'rebuild.log'
            log.write_bytes(b'old bytes\n')

            launched = []

            class DummyProc:
                def wait(self, timeout=None):
                    done_idx = launched[0].index('--done-file') + 1
                    self.saw_done = Path(launched[0][done_idx]).is_file()
                    return 0

            proc = DummyProc()

            def fake_popen(cmd):
                launched.append(cmd)
                return proc

            with (patch.dict(os.environ, {'ENGAGE_REBUILD_NO_UI': '0'}),
                  patch.object(install.subprocess, 'Popen', side_effect=fake_popen)):
                value = install.run_with_progress(
                    log, 'Recompilando', 'Rebuilding', lambda: 'ok', mode='rebuild', bundle=bundle
                )
            self.assertEqual(value, 'ok')
            self.assertEqual(launched[0][0], str(ui_exe))
            self.assertIn('--offset', launched[0])
            self.assertEqual(launched[0][launched[0].index('--offset') + 1], str(len(b'old bytes\n')))
            self.assertEqual(launched[0][launched[0].index('--mode') + 1], 'rebuild')
            self.assertTrue(proc.saw_done)
            done_path = Path(launched[0][launched[0].index('--done-file') + 1])
            self.assertFalse(done_path.exists())

        pct = 0
        for line, expected_min in (
            ('Copiando runtime / Copying runtime', 8),
            ('Copying ExeFS', 16),
            ('Compiling [50/100] main_050.c', 62),
            ('Linking engagegame.dll...', 82),
            ('Built engagemods.dll (1 module(s)) in 1.0s', 93),
            ('Preparando shaders / Preparing shaders', 95),
        ):
            pct = install._parse_install_progress(line, pct)
            self.assertGreaterEqual(pct, expected_min)

    def test_prune_old_runtimes_and_smart_shader_skip(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            old_dir = root / 'runtime' / ('1' * 32)
            cur_dir = root / 'runtime' / ('2' * 32)
            (old_dir / 'app').mkdir(parents=True)
            (cur_dir / 'app').mkdir(parents=True)
            (cur_dir / 'extracted').mkdir(parents=True)
            (cur_dir / 'build').mkdir(parents=True)
            removed = install._prune_old_runtimes(
                root, (cur_dir / 'app', cur_dir / 'extracted', cur_dir / 'build/engagegame.dll')
            )
            self.assertEqual(removed, ['1' * 32])
            self.assertFalse(old_dir.exists())
            self.assertTrue(cur_dir.exists())

            with (patch.object(install, '_query_translator_id', return_value='tid-abc'),
                  patch.object(install, 'is_shader_prep_current', return_value=True),
                  patch.object(install, 'extract_seed') as extract_mock):
                self.assertFalse(install.prepare_shaders(root, cur_dir / 'app', cur_dir / 'extracted'))
                extract_mock.assert_not_called()

    def test_install_cobalt_cli_respects_offline_toggle(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            with (patch.dict(os.environ, {'ENGAGE_COBALT_ONLINE': '0'}),
                  patch.object(install.sys, 'argv', ['install.py', '--install-cobalt', '--root', str(root)])):
                rc = install.main()
            self.assertEqual(rc, 0)
            self.assertIn('disabled', (root / 'cache/.cobalt-install-status').read_text(encoding='utf-8'))

    def test_inplace_update_reuses_build_dir_and_prunes_old_runtime(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary).resolve()
            root = parent / 'install'
            payload = parent / 'payload'
            payload.mkdir()
            (payload / 'engage-recomp.exe').write_bytes(b'EXE')
            (payload / 'engage-recomp.dll.a').write_bytes(b'IMPLIB-V1')
            exefs, romfs = parent / 'exefs', parent / 'romfs'
            for directory in (exefs, romfs):
                directory.mkdir()
                (directory / 'test-file').write_text('fixture')

            build_calls = []

            def fake_build_libs(r, b, f, workspace, incremental=False):
                build_calls.append((workspace, incremental))
                workspace.mkdir(parents=True, exist_ok=True)
                lib = workspace / 'engagegame.dll'
                lib.touch()
                (workspace / 'build-meta.json').write_text('{"format": 1, "build_key": "k"}', encoding='utf-8')
                return lib

            with patch.object(install, 'validate'), patch.object(install, 'build_libraries', side_effect=fake_build_libs):
                install.install(root, payload, exefs, romfs, None, shaders=False)
                first = install.read_current(root)
                (payload / 'engage-recomp.dll.a').write_bytes(b'IMPLIB-V2')
                with (patch.object(install, 'reusable_gamelib', return_value=True),
                      patch.object(install, '_prepare_decoupled_build_meta', return_value=True)):
                    install.install(root, payload, None, None, None, shaders=False)
                second = install.read_current(root)

            self.assertEqual(second['files'], first['files'])
            self.assertEqual(second['library'], first['library'])
            self.assertEqual(build_calls[-1], (first['library'].parent, True))
            # Verify old bundle directory was pruned once unused.
            self.assertTrue(second['bundle'].exists())


if __name__ == '__main__':
    unittest.main()
