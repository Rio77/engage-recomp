from pathlib import Path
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


if __name__ == '__main__':
    unittest.main()
