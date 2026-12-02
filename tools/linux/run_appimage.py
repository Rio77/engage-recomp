#!/usr/bin/env python3
"""Launch Engage Recomp directly from cached runtime/ when available, falling back
to private temporary extraction with orphan cleanup and signal propagation (MIT)."""
import errno
import fcntl
import hashlib
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time


class _SignalExit(BaseException):
    def __init__(self, signum):
        self.signum = signum


def _pid_uid(pid_dir: Path):
    try:
        return pid_dir.lstat().st_uid
    except OSError:
        return None


def _proc_references(targets):
    """Return True for paths referenced in live own-UID processes under /proc."""
    matched = set()
    if not targets:
        return matched
    uid = os.getuid()
    needles = [str(p) for p in targets]
    proc_root = Path('/proc')
    try:
        entries = list(proc_root.iterdir())
    except OSError:
        return matched
    for entry in entries:
        if not entry.name.isdigit():
            continue
        if _pid_uid(entry) != uid:
            continue
        blobs = []
        for link in ('exe', 'cwd'):
            try:
                blobs.append(os.readlink(entry / link))
            except OSError:
                pass
        try:
            blobs.append((entry / 'maps').read_text(errors='ignore'))
        except OSError:
            pass
        if not blobs:
            continue
        haystack = '\n'.join(blobs)
        for needle in needles:
            if needle in haystack:
                matched.add(needle)
    return matched


def cleanup_orphaned_temp_dirs(tmp_root=None, *, now=None):
    """Remove leftover /tmp/engage-recomp-* and /tmp/appimage_extracted_* dirs owned by UID."""
    root = Path(tmp_root) if tmp_root is not None else Path(tempfile.gettempdir())
    if not root.is_dir():
        return []
    uid = os.getuid()
    now_ts = time.time() if now is None else now
    engage_candidates = []
    appimage_candidates = []
    try:
        children = list(root.iterdir())
    except OSError:
        return []
    for entry in children:
        name = entry.name
        if not (name.startswith('engage-recomp-') or name.startswith('appimage_extracted_')):
            continue
        try:
            if entry.is_symlink():
                continue
            st = entry.lstat()
        except OSError:
            continue
        if st.st_uid != uid or not entry.is_dir():
            continue
        if name.startswith('engage-recomp-'):
            engage_candidates.append((entry, st))
        else:
            appimage_candidates.append((entry, st))

    removed = []
    proc_check = []
    for entry, st in engage_candidates:
        lock_path = entry / '.runner.lock'
        if lock_path.exists() and not lock_path.is_symlink():
            fd = None
            try:
                fd = os.open(lock_path, os.O_RDONLY)
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError as err:
                if err.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EACCES):
                    continue  # live runner holds the lock
            finally:
                if fd is not None:
                    try:
                        os.close(fd)
                    except OSError:
                        pass
            shutil.rmtree(entry, ignore_errors=True)
            removed.append(entry)
        else:
            if now_ts - st.st_mtime >= 5.0:
                proc_check.append(entry)
    for entry, st in appimage_candidates:
        if now_ts - st.st_mtime >= 1.0:
            proc_check.append(entry)

    if proc_check:
        live = _proc_references(proc_check)
        for entry in proc_check:
            if str(entry) not in live:
                shutil.rmtree(entry, ignore_errors=True)
                removed.append(entry)
    return removed


def _find_root(argv):
    for idx, arg in enumerate(argv):
        if arg == '--root' and idx + 1 < len(argv):
            return Path(argv[idx + 1]).expanduser().resolve()
        if arg.startswith('--root='):
            return Path(arg.split('=', 1)[1]).expanduser().resolve()
    return None


def _file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def _runtime_ready(root: Path, application: Path):
    """Return runtime AppRun path if runtime/ is ready or can be extracted once."""
    if root is None or not root.is_dir():
        return None
    runtime_dir = root / 'runtime'
    if runtime_dir.is_symlink():
        return None
    apprun = runtime_dir / 'AppRun'
    stamp = runtime_dir / '.runtime-digest'
    stat_file = runtime_dir / '.runtime-stat'
    try:
        st = application.stat()
        cur_stat = f'{st.st_mtime_ns}:{st.st_size}'
    except OSError:
        return None

    if apprun.is_file() and stamp.is_file():
        try:
            if stat_file.is_file() and stat_file.read_text(encoding='ascii').strip() == cur_stat:
                return apprun
        except OSError:
            pass
        # Fallback to hash check if stat file wasn't written yet (e.g. from install_core).
        digest_hex = application.stem if len(application.stem) == 64 else _file_sha256(application)
        try:
            if stamp.read_text(encoding='ascii').strip() == digest_hex:
                try:
                    stat_file.write_text(cur_stat + '\n', encoding='ascii')
                except OSError:
                    pass
                return apprun
        except OSError:
            pass
    else:
        digest_hex = application.stem if len(application.stem) == 64 else _file_sha256(application)

    work_parent = root / '.installer-work'
    if not work_parent.is_dir():
        return None
    stage = Path(tempfile.mkdtemp(prefix='runtime-', dir=work_parent))
    old_dir = Path(tempfile.mkdtemp(prefix='runtime-old-', dir=work_parent))
    shutil.rmtree(old_dir, ignore_errors=True)
    try:
        res = subprocess.run(
            [str(application), '--appimage-extract'],
            cwd=stage,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=300,
        )
        extracted = stage / 'squashfs-root'
        if res.returncode != 0 or not (extracted / 'AppRun').is_file():
            return None
        (extracted / 'AppRun').chmod((extracted / 'AppRun').stat().st_mode | 0o111)
        (extracted / '.runtime-digest').write_text(digest_hex + '\n', encoding='ascii')
        (extracted / '.runtime-stat').write_text(cur_stat + '\n', encoding='ascii')
        if runtime_dir.exists():
            os.replace(runtime_dir, old_dir)
        try:
            os.replace(extracted, runtime_dir)
        except Exception:
            if old_dir.exists() and not runtime_dir.exists():
                os.replace(old_dir, runtime_dir)
            raise
        return runtime_dir / 'AppRun'
    except (OSError, subprocess.SubprocessError):
        return None
    finally:
        shutil.rmtree(stage, ignore_errors=True)
        shutil.rmtree(old_dir, ignore_errors=True)


def _run_with_signal_forwarding(cmd, env):
    proc = subprocess.Popen(cmd, env=env)
    received = {'sig': None}

    def _on_signal(signum, _frame):
        first = received['sig'] is None
        received['sig'] = signum
        if proc.poll() is None:
            try:
                proc.send_signal(signum)
            except OSError:
                pass
        if first:
            raise _SignalExit(signum)

    old_handlers = {}
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        try:
            old_handlers[sig] = signal.signal(sig, _on_signal)
        except (OSError, ValueError):
            pass
    try:
        try:
            return proc.wait()
        except _SignalExit as exc:
            deadline = time.monotonic() + 5.0
            while proc.poll() is None and time.monotonic() < deadline:
                time.sleep(0.05)
            if proc.poll() is None:
                try:
                    proc.kill()
                except OSError:
                    pass
                proc.wait()
            return 128 + exc.signum
    finally:
        for sig, prev in old_handlers.items():
            try:
                signal.signal(sig, prev)
            except (OSError, ValueError):
                pass


def main():
    cleanup_orphaned_temp_dirs()
    application = Path(sys.argv[1]).resolve(strict=True)
    args = sys.argv[2:]
    root = _find_root(args)
    direct_enabled = os.environ.get('ENGAGE_DIRECT_LAUNCH', '1') != '0'
    if direct_enabled and root is not None:
        apprun = _runtime_ready(root, application)
        if apprun is not None:
            environment = dict(os.environ)
            environment.pop('APPIMAGE_EXTRACT_AND_RUN', None)
            environment['APPDIR'] = str(apprun.parent)
            environment['APPIMAGE'] = str(application)
            return _run_with_signal_forwarding([str(apprun), *args], env=environment)

    temporary = tempfile.mkdtemp(prefix='engage-recomp-')
    lock_fd = None
    try:
        lock_path = Path(temporary) / '.runner.lock'
        lock_fd = os.open(lock_path, os.O_CREAT | os.O_RDWR, 0o600)
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        environment = dict(os.environ, TMPDIR=temporary, APPIMAGE_EXTRACT_AND_RUN='1')
        return _run_with_signal_forwarding([str(application), *args], env=environment)
    finally:
        if lock_fd is not None:
            try:
                fcntl.flock(lock_fd, fcntl.LOCK_UN)
                os.close(lock_fd)
            except OSError:
                pass
        shutil.rmtree(temporary, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
