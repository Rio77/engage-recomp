"""Unit tests for code mods (tools/modpatch.py): IPS / IPS32 / pchtxt parsing, mod discovery and classification."""
from pathlib import Path
import sys
import tempfile
import unittest

TOOLS_DIR = Path(__file__).resolve().parents[1]
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import modpatch

BID = modpatch.MAIN_BUILD_ID


def ips(records, ips32=False):
    w = 4 if ips32 else 3
    out = bytearray(b'IPS32' if ips32 else b'PATCH')
    for off, data in records:
        out += off.to_bytes(w, 'big') + len(data).to_bytes(2, 'big') + data
    return bytes(out + (b'EEOF' if ips32 else b'EOF'))


class FakeNso:
    def __init__(self):
        self.build_id = BID
        self.text = (0, 0x1000)
        self.image = bytearray(0x2000)
        for a in range(0, 0x1000, 4):
            self.image[a:a + 4] = (0xD503201F).to_bytes(4, 'little')  # nop


class ParseTests(unittest.TestCase):
    def test_ips_records_and_rle(self):
        data = ips([(0x100, b'\x01\x02')]) [:-3] + (0x200).to_bytes(3, 'big') + b'\0\0' + b'\x00\x03\xAA' + b'EOF'
        self.assertEqual(modpatch.parse_ips(data), [(0x100, b'\x01\x02'), (0x200, b'\xAA\xAA\xAA')])

    def test_ips32_offsets_above_16_mib(self):
        self.assertEqual(modpatch.parse_ips(ips([(0x1A3A074, b'\x1F\x20\x03\xD5')], ips32=True)),
                         [(0x1A3A074, b'\x1F\x20\x03\xD5')])

    def test_not_ips_and_truncated(self):
        with self.assertRaises(ValueError):
            modpatch.parse_ips(b'NOTIPS')
        with self.assertRaises(ValueError):
            modpatch.parse_ips(b'PATCH\x00\x01\x00\x00\x05ab')

    def test_pchtxt_shift_enabled_disabled_and_stop(self):
        text = ('@nsobid-8C08B9719E085F91847B5E0F935D9488\n'
                '@flag offset_shift 0x100\n'
                '// a comment\n'
                '@enabled\n'
                '00001000 1F2003D5\n'
                '@disabled\n'
                '00002000 00000000\n'
                '@enabled\n'
                '00003000 "hi"\n'
                '@stop\n'
                '@enabled\n'
                '00004000 FFFFFFFF\n')
        self.assertEqual(modpatch.parse_pchtxt(text), [(0x1100, bytes.fromhex('1F2003D5')), (0x3100, b'hi\0')])

    def test_pchtxt_other_build_id_or_none(self):
        self.assertIsNone(modpatch.parse_pchtxt('@nsobid-0123456789ABCDEF0123456789ABCDEF\n@enabled\n0 00\n'))
        self.assertIsNone(modpatch.parse_pchtxt('@enabled\n0 00\n'))

    def test_branch_targets(self):
        self.assertEqual(modpatch.branch_target(0x14000004, 0x1000), 0x1010)      # b +0x10
        self.assertEqual(modpatch.branch_target(0x97FFFFFF, 0x1000), 0xFFC)       # bl -4
        self.assertEqual(modpatch.branch_target(0x54000040, 0x1000), 0x1008)      # b.eq +8
        self.assertEqual(modpatch.branch_target(0xB4000060, 0x1000), 0x100C)      # cbz x0, +0xc
        self.assertEqual(modpatch.branch_target(0x36000080, 0x1000), 0x1010)      # tbz w0, #0, +0x10
        self.assertIsNone(modpatch.branch_target(0xD503201F, 0x1000))             # nop


class ScanTests(unittest.TestCase):
    def test_atmosphere_cobalt_pchtxt_disabled_and_foreign(self):
        with tempfile.TemporaryDirectory() as tmp:
            mods = Path(tmp)
            a = mods / 'A 60fps/exefs_patches/fps'
            a.mkdir(parents=True)
            (a / (BID.upper() + '0' * 32 + '.ips')).write_bytes(ips([(0x104, b'\xAA')]))
            (a / ('56EC24747EC9E7F19B3EFB062483A19D1DA091A8' + '.ips')).write_bytes(ips([(0x104, b'\xBB')]))
            b = mods / 'B cobalt'
            (b / 'sub').mkdir(parents=True)
            (b / 'limit.ips').write_bytes(ips([(0x1108, b'\x01')], ips32=True))
            (b / 'sub/notroot.ips').write_bytes(ips([(0x1109, b'\x02')]))
            c = mods / 'C pch'
            c.mkdir()
            (c / 'x.pchtxt').write_text('@nsobid-' + BID + '\n@enabled\n00000110 CC\n')
            (mods / '.D off').mkdir()
            (mods / '.D off/x.ips').write_bytes(ips([(0x100, b'\xDD')]))
            got = modpatch.scan_mods(str(mods))
            self.assertEqual([m.name for m in got], ['A 60fps', 'B cobalt', 'C pch'])
            self.assertEqual(got[0].patches, [(0x4, b'\xAA')])
            self.assertEqual([w for _, w in got[0].ignored], ['for another module or game version'])
            self.assertEqual(got[1].patches, [(0x1008, b'\x01')])
            self.assertEqual(got[2].patches, [(0x10, b'\xCC')])

    def test_same_patch_file_twice_counts_once_and_macosx_is_skipped(self):
        # GameBanana zips: the .ips at the folder's root and again in exefs/ (for emulators), and a Mac's __MACOSX
        with tempfile.TemporaryDirectory() as tmp:
            mods = Path(tmp)
            a = mods / 'FEE_DoubleSP'
            (a / 'exefs').mkdir(parents=True)
            data = ips([(0x104, b'\x20\x78\x1f\x53')])
            (a / (BID.upper() + '.ips')).write_bytes(data)
            (a / 'exefs' / (BID.upper() + '.ips')).write_bytes(data)
            (mods / '__MACOSX/FEE_DoubleSP').mkdir(parents=True)
            (mods / '__MACOSX/FEE_DoubleSP/._x.pchtxt').write_bytes(b'\x00\x05\x16\x07junk')
            got = modpatch.scan_mods(str(mods))
            self.assertEqual([m.name for m in got], ['FEE_DoubleSP'])
            self.assertEqual(got[0].files, [BID.upper() + '.ips'])
            self.assertEqual(got[0].patches, [(0x4, b'\x20\x78\x1f\x53')])
            self.assertEqual(modpatch.classify(got[0], (0, 0x1000), 0x2000), (4, 0, 0))

    def test_classify_and_code_words_later_mod_wins(self):
        nso = FakeNso()
        first, second = modpatch.Mod('a'), modpatch.Mod('b')
        first.patches = [(0x10, b'\x00\x00\x00\x00'), (0x1800, b'\x05')]
        second.patches = [(0x12, b'\x80\x52')]                                   # overrides first's upper half
        self.assertEqual(modpatch.classify(first, nso.text, len(nso.image)), (4, 1, 0))
        self.assertEqual(modpatch.code_words([first, second], nso.text, nso.image), {0x10: 0x52800000})

    def test_unchanged_words_are_not_variants(self):
        nso = FakeNso()
        m = modpatch.Mod('same')
        m.patches = [(0x20, (0xD503201F).to_bytes(4, 'little'))]
        self.assertEqual(modpatch.code_words([m], nso.text, nso.image), {})

    def test_code_variants_from_folder(self):
        nso = FakeNso()
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'm').mkdir()
            (Path(tmp) / 'm/patch.ips').write_bytes(ips([(0x100 + 0x40, (0x52800020).to_bytes(4, 'little'))]))
            self.assertEqual(modpatch.code_variants(tmp, nso), {0x40: [0x52800020]})
            self.assertEqual(modpatch.code_variants(None, nso), {})

    def test_switched_off_mod_is_listed_and_compiled_on_its_own(self):
        # F1 > Mods switches a mod off by naming its folder .<name>: the generator still compiles its code in (alone,
        # not overlaid on the others), so switching it on needs no rebuild
        nso = FakeNso()
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'a').mkdir()
            (Path(tmp) / 'a/p.ips').write_bytes(ips([(0x100 + 0x40, (0x52800020).to_bytes(4, 'little'))]))
            (Path(tmp) / '.b').mkdir()
            (Path(tmp) / '.b/p.ips').write_bytes(ips([(0x100 + 0x40, (0x52800040).to_bytes(4, 'little')),
                                                       (0x100 + 0x80, (0x52800060).to_bytes(4, 'little'))]))
            self.assertEqual([m.name for m in modpatch.scan_mods(tmp)], ['a'])
            both = modpatch.scan_mods(tmp, include_off=True)
            self.assertEqual([(m.name, m.on) for m in both], [('a', True), ('b', False)])
            self.assertEqual(modpatch.code_variants(tmp, nso), {0x40: [0x52800020, 0x52800040], 0x80: [0x52800060]})


if __name__ == '__main__':
    unittest.main()


class CoverageTests(unittest.TestCase):
    """engage_build.missing_code_patches: what the installer checks before keeping the game library."""

    def setUp(self):
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import engage_build
        self.eb = engage_build
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.main = root / 'main'
        hdr = bytearray(0x100)
        hdr[:4] = b'NSO0'
        hdr[0x14:0x1C] = (0).to_bytes(4, 'little') + (0x1000).to_bytes(4, 'little')    # .text 0..0x1000
        hdr[0x34:0x3C] = (0x1000).to_bytes(4, 'little') + (0x1000).to_bytes(4, 'little')  # .data
        hdr[0x40:0x50] = bytes.fromhex(BID)
        self.main.write_bytes(bytes(hdr))
        self.lib = root / 'engagegame.so'
        self.lib.write_bytes(b'')
        self.cheats = root / 'cheats.txt'
        self.mods = root / 'mods'

    def tearDown(self):
        self.tmp.cleanup()

    def variants(self, text):
        self.lib.with_suffix('.so.cheats').write_text(text)

    def test_nothing_needed(self):
        self.variants('')
        self.assertEqual(self.eb.missing_code_patches(self.lib, self.main, None, None), [])

    def test_code_cheat_covered_or_missing_data_cheat_never(self):
        self.cheats.write_text('[Exp]\n040B0000 00000040 52800020\n[Money]\n580F0000 00001800\n')
        self.variants('')
        self.assertEqual(self.eb.missing_code_patches(self.lib, self.main, self.cheats, None), ['cheat Exp'])
        self.variants('40 52800020\n')
        self.assertEqual(self.eb.missing_code_patches(self.lib, self.main, self.cheats, None), [])

    def test_code_mod_partial_word_and_data_mod(self):
        (self.mods / 'Code').mkdir(parents=True)
        (self.mods / 'Code/p.ips').write_bytes(ips([(0x100 + 0x42, b'\x80\x52')]))
        (self.mods / 'Data').mkdir()
        (self.mods / 'Data/p.ips').write_bytes(ips([(0x100 + 0x1800, b'\x01')]))
        self.variants('')
        self.assertEqual(self.eb.missing_code_patches(self.lib, self.main, None, self.mods), ['mod Code'])
        self.variants('40 52800020\n')  # (the compiled word has the mod's two upper bytes)
        self.assertEqual(self.eb.missing_code_patches(self.lib, self.main, None, self.mods), [])
        self.variants('40 12340020\n')
        self.assertEqual(self.eb.missing_code_patches(self.lib, self.main, None, self.mods), ['mod Code'])


class InstallReuseTests(unittest.TestCase):
    """Updating keeps the game library with cheats / code mods; only what it lacks is rebuilt (incrementally)."""

    def run_install(self, variants):
        from types import SimpleNamespace
        from unittest import mock
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import app
        import engage_build
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            root = tmp / 'install_root'
            exefs, romfs = tmp / 'src/exefs', tmp / 'src/romfs'
            exefs.mkdir(parents=True)
            hdr = bytearray(0x100)
            hdr[:4] = b'NSO0'
            hdr[0x14:0x1C] = (0).to_bytes(4, 'little') + (0x1000).to_bytes(4, 'little')
            hdr[0x40:0x50] = bytes.fromhex(BID)
            for name in ('main', 'sdk', 'subsdk0'):
                (exefs / name).write_bytes(bytes(hdr))
            romfs.mkdir(parents=True)
            (romfs / 'f').write_bytes(b'y')
            app_img = tmp / 'Engage.AppImage'
            app_img.write_bytes(b'fake-appimage')
            built = tmp / 'built/engagegame.so'  # (what a full build makes)
            built.parent.mkdir()
            built.write_bytes(b'compiled library')
            built.with_suffix('.so.id').write_text(engage_build.GAMELIB_ID + '\n')
            built.with_suffix('.so.cheats').write_text(variants)
            commands = []

            class FakeProc:
                returncode = 0
                pid = 999999
                def poll(self): return 0

            def fake_popen(cmd, **kw):  # (the worker: copies the files and the reused library, as app.main does)
                commands.append(cmd)
                staged = Path(cmd[cmd.index('--worker') + 1]) / 'data/extracted'
                shutil.copytree(exefs, staged / 'exefs')
                (staged / 'romfs').mkdir(parents=True)
                reuse = Path(cmd[cmd.index('--reuse-gamelib') + 1]) if '--reuse-gamelib' in cmd else built
                for suffix in ('.so', '.so.id', '.so.cheats'):
                    shutil.copy2(reuse.with_suffix(suffix), staged / ('engagegame' + suffix))
                return FakeProc()

            args = SimpleNamespace(root=root, exefs=exefs, romfs=romfs, dlc=None, no_dlc=True, noninteractive=True,
                                   appimage=app_img, no_shaders=True, force=False)
            import shutil
            with mock.patch.object(app, 'validate'), \
                 mock.patch.object(app, 'launchers'), \
                 mock.patch.object(app.shutil, 'disk_usage', return_value=SimpleNamespace(free=100 * 1024**3)), \
                 mock.patch.object(app.subprocess, 'Popen', side_effect=fake_popen), \
                 mock.patch.object(app, 'rebuild_gamelib') as rebuild:
                app.install(args)  # first install: built
                built.write_bytes(b'must not be used')
                (root / 'cheats.txt').write_text('[Exp]\n040B0000 00000040 52800020\n')
                app.install(args)  # update with cheats.txt: kept
            self.assertNotIn('--reuse-gamelib', commands[0])
            self.assertIn('--reuse-gamelib', commands[1])
            self.assertEqual((root / 'extracted/engagegame.so').read_bytes(), b'compiled library')
            return rebuild.call_count

    def test_cheats_already_compiled_in_no_rebuild(self):
        self.assertEqual(self.run_install('40 52800020\n'), 0)

    def test_cheat_not_compiled_in_incremental_rebuild(self):
        self.assertEqual(self.run_install(''), 1)
