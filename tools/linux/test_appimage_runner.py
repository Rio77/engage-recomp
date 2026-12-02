import hashlib
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import install_core
import run_appimage


class Runner(unittest.TestCase):
    def test_private_extraction_directories_and_cleanup(self):
        command = [sys.executable, str(Path(__file__).with_name('run_appimage.py')),
                   '/bin/sh', '-c', 'printf "%s" "$TMPDIR"; sleep 0.1']
        children = [subprocess.Popen(command, stdout=subprocess.PIPE, text=True) for _ in range(2)]
        paths = [process.communicate(timeout=10)[0] for process in children]
        self.assertNotEqual(*paths)
        for path in paths:
            self.assertTrue(Path(path).name.startswith('engage-recomp-'))
            self.assertFalse(Path(path).exists())
        self.assertTrue(all(process.returncode == 0 for process in children))

    def test_exit_status_preserved(self):
        result = subprocess.run([sys.executable, str(Path(__file__).with_name('run_appimage.py')),
                                 '/bin/sh', '-c', 'exit 7'])
        self.assertEqual(result.returncode, 7)

    def test_sigterm_cleans_temporary_directory_and_kills_child(self):
        with tempfile.TemporaryDirectory() as sandbox:
            info_file = Path(sandbox) / 'child.txt'
            runner = subprocess.Popen(
                [sys.executable, str(Path(__file__).with_name('run_appimage.py')),
                 '/bin/sh', '-c',
                 'printf "%s\\n%s\\n" "$$" "$TMPDIR" > "$1"; while :; do sleep 0.1; done',
                 'sh', str(info_file)],
                env={**os.environ, 'TMPDIR': sandbox},
            )
            deadline = time.monotonic() + 5.0
            while not info_file.exists() or len(info_file.read_text().splitlines()) < 2:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.02)
            child_pid_s, tmp_path_s = info_file.read_text().splitlines()[:2]
            child_pid = int(child_pid_s)
            tmp_path = Path(tmp_path_s)
            self.assertTrue(tmp_path.is_dir())
            runner.terminate()
            rc = runner.wait(timeout=10)
            self.assertEqual(rc, 128 + signal.SIGTERM)
            self.assertFalse(tmp_path.exists())
            deadline = time.monotonic() + 2.0
            alive = True
            while time.monotonic() < deadline:
                try:
                    os.kill(child_pid, 0)
                    time.sleep(0.02)
                except ProcessLookupError:
                    alive = False
                    break
            self.assertFalse(alive)

    def test_double_sigterm_still_kills_stubborn_child_and_cleans_tmp(self):
        with tempfile.TemporaryDirectory() as sandbox:
            info_file = Path(sandbox) / 'child.txt'
            runner = subprocess.Popen(
                [sys.executable, str(Path(__file__).with_name('run_appimage.py')),
                 '/bin/sh', '-c',
                 'trap "" TERM; printf "%s\\n%s\\n" "$$" "$TMPDIR" > "$1"; while :; do sleep 0.1; done',
                 'sh', str(info_file)],
                env={**os.environ, 'TMPDIR': sandbox},
            )
            deadline = time.monotonic() + 5.0
            while not info_file.exists() or len(info_file.read_text().splitlines()) < 2:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.02)
            child_pid_s, tmp_path_s = info_file.read_text().splitlines()[:2]
            child_pid = int(child_pid_s)
            tmp_path = Path(tmp_path_s)
            self.assertTrue(tmp_path.is_dir())
            runner.terminate()
            time.sleep(0.15)
            runner.terminate()
            rc = runner.wait(timeout=10)
            self.assertEqual(rc, 128 + signal.SIGTERM)
            self.assertFalse(tmp_path.exists())
            deadline = time.monotonic() + 2.0
            alive = True
            while time.monotonic() < deadline:
                try:
                    os.kill(child_pid, 0)
                    time.sleep(0.02)
                except ProcessLookupError:
                    alive = False
                    break
            self.assertFalse(alive)

    def test_startup_orphan_cleanup_preserves_live_sibling(self):
        with tempfile.TemporaryDirectory() as sandbox:
            sb = Path(sandbox)
            dead_runner_dir = sb / 'engage-recomp-dead123'
            dead_runner_dir.mkdir()
            (dead_runner_dir / '.runner.lock').write_text('')
            dead_appimage_dir = sb / 'appimage_extracted_dead123'
            dead_appimage_dir.mkdir()
            old_ts = time.time() - 60.0
            os.utime(dead_appimage_dir, (old_ts, old_ts))

            ready_file = sb / 'live.txt'
            sibling = subprocess.Popen(
                [sys.executable, str(Path(__file__).with_name('run_appimage.py')),
                 '/bin/sh', '-c', 'printf "%s\\n" "$TMPDIR" > "$1"; sleep 1',
                 'sh', str(ready_file)],
                env={**os.environ, 'TMPDIR': str(sb)},
            )
            try:
                deadline = time.monotonic() + 5.0
                while not ready_file.exists() or not ready_file.read_text().strip():
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(0.02)
                live_dir = Path(ready_file.read_text().strip())
                self.assertTrue(live_dir.is_dir())
                run_appimage.cleanup_orphaned_temp_dirs(sb)
                self.assertFalse(dead_runner_dir.exists())
                self.assertFalse(dead_appimage_dir.exists())
                self.assertTrue(live_dir.is_dir())
            finally:
                sibling.wait(timeout=10)
                self.assertFalse(live_dir.exists())

    def test_direct_runtime_launch_and_fallback_toggle(self):
        with tempfile.TemporaryDirectory() as sandbox:
            sb = Path(sandbox)
            inst_root = sb / 'install'
            inst = install_core.Installation(inst_root)
            extract_count = sb / 'extracts.txt'
            fake_app = sb / 'Engage-Recomp.AppImage'
            fake_app.write_text(
                '#!/bin/sh\n'
                'if [ "${1:-}" = "--appimage-extract" ]; then\n'
                f'  echo extract >> "{extract_count}"\n'
                '  mkdir -p squashfs-root\n'
                '  cat > squashfs-root/AppRun <<\'EOF\'\n'
                '#!/bin/sh\n'
                'printf "DIRECT:%s:%s\\n" "${APPIMAGE_EXTRACT_AND_RUN:-unset}" "$*"\n'
                'EOF\n'
                '  chmod 755 squashfs-root/AppRun\n'
                '  exit 0\n'
                'fi\n'
                'printf "FALLBACK:%s:%s:%s\\n" "${APPIMAGE_EXTRACT_AND_RUN:-unset}" "$TMPDIR" "$*"\n'
            )
            fake_app.chmod(0o755)
            app_hash = hashlib.sha256(fake_app.read_bytes()).hexdigest()
            self.assertTrue(inst.install_runtime(fake_app, app_hash))
            self.assertTrue((inst_root / 'runtime/AppRun').is_file())
            self.assertEqual(len(extract_count.read_text().splitlines()), 1)

            tmp_sb = sb / 'tmp'
            tmp_sb.mkdir()
            # Direct launch (default): uses runtime/AppRun, no extraction, no engage-recomp-* temp dir
            res1 = subprocess.run(
                [sys.executable, str(Path(__file__).with_name('run_appimage.py')),
                 str(fake_app), '--root', str(inst_root), '--play'],
                capture_output=True, text=True, check=True,
                env={**os.environ, 'TMPDIR': str(tmp_sb)},
            )
            self.assertIn('DIRECT:unset:--root', res1.stdout)
            self.assertEqual(list(tmp_sb.iterdir()), [])
            self.assertEqual(len(extract_count.read_text().splitlines()), 1)

            # Fallback toggle ENGAGE_DIRECT_LAUNCH=0: launches fake_app with APPIMAGE_EXTRACT_AND_RUN=1 and cleans up
            res2 = subprocess.run(
                [sys.executable, str(Path(__file__).with_name('run_appimage.py')),
                 str(fake_app), '--root', str(inst_root), '--play'],
                capture_output=True, text=True, check=True,
                env={**os.environ, 'TMPDIR': str(tmp_sb), 'ENGAGE_DIRECT_LAUNCH': '0'},
            )
            self.assertIn('FALLBACK:1:', res2.stdout)
            self.assertEqual(list(tmp_sb.iterdir()), [])


if __name__ == '__main__':
    unittest.main()
