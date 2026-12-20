"""Crash-recoverable Linux installation; never replaces saves or configuration.

SPDX-License-Identifier: MIT
"""
from __future__ import annotations
import contextlib
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import uuid
if os.name == 'nt':
    import msvcrt
else:
    import fcntl


class InstallError(RuntimeError):
    pass


def sync_dir(path: Path):
    if os.name == 'nt':
        return
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def atomic_json(path: Path, value):
    tmp = path.with_name(path.name + '.tmp')
    with tmp.open('w', encoding='utf-8', newline='\n') as f:
        json.dump(value, f, indent=2)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)
    sync_dir(path.parent)


def digest(path: Path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def sync_tree(root):
    # On Linux, syncfs() commits all buffered data/metadata on the mount in one syscall
    # instead of 200,000+ individual file fsyncs over RomFS.
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        syncfs = getattr(libc, 'syncfs', None)
        if syncfs is not None:
            syncfs.argtypes = [ctypes.c_int]
            syncfs.restype = ctypes.c_int
            fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(fd)
                if syncfs(fd) == 0:
                    return
            finally:
                os.close(fd)
    except OSError:
        pass
    for directory, _, names in os.walk(root, topdown=False, followlinks=False):
        for name in names:
            p = Path(directory) / name
            if p.is_symlink():
                continue
            with p.open('rb') as f:
                os.fsync(f.fileno())
        sync_dir(directory)


class Installation:
    def __init__(self, root, app_dirs=True):
        root = Path(root).expanduser()
        if root.is_symlink():
            raise InstallError('The installation folder must not be a symbolic link.')
        self.root = root.resolve()
        if self.root == Path(self.root.anchor) or self.root == Path.home().resolve():
            raise InstallError('Choose a dedicated Engage installation folder.')
        self.root.mkdir(parents=True, exist_ok=True)
        # app_dirs=False skips apps/ and runtime/ when launched unpacked (e.g. RecompLauncher).
        dirs = (('apps', 'runtime') if app_dirs else ()) + ('Amiibo', '.installer-work', '.recovery')
        for name in dirs:
            p = self.root / name
            if p.is_symlink():
                raise InstallError(f'Unsafe installation folder: {name}')
            p.mkdir(exist_ok=True)
        if (self.root / 'extracted').is_symlink():
            raise InstallError('The installed game folder must not be a symbolic link.')
        self.journal = self.root / '.install-journal.json'

    @contextlib.contextmanager
    def lock(self):
        with (self.root / '.install.lock').open('a+b') as f:
            try:
                if os.name == 'nt':
                    f.seek(0)
                    msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError as e:
                raise InstallError('Engage or another installer is already running.') from e
            try:
                yield f.fileno()
            finally:
                if os.name == 'nt':
                    f.seek(0)
                    msvcrt.locking(f.fileno(), msvcrt.LK_UNLCK, 1)
                else:
                    fcntl.flock(f, fcntl.LOCK_UN)

    def workspace(self):
        token = uuid.uuid4().hex
        p = self.root / '.installer-work' / token
        p.mkdir()
        (p / '.owned').write_text(token, encoding='ascii')
        (p / 'data').mkdir()
        return token, p

    def _paths(self, token):
        if not re.fullmatch('[0-9a-f]{32}', token):
            raise InstallError('Invalid installation recovery record.')
        work = self.root / '.installer-work' / token
        backup = self.root / '.recovery' / ('extracted-' + token)
        for p in (work, backup, self.root / 'extracted'):
            if p.is_symlink():
                raise InstallError('A recovery path is a symbolic link.')
            if not p.resolve().is_relative_to(self.root):
                raise InstallError('Recovery path escapes the installation.')
        return work, backup, self.root / 'extracted'

    def add_app(self, source, expected_sha256):
        if not re.fullmatch('[0-9a-f]{64}', expected_sha256):
            raise InstallError('Invalid application checksum.')
        target = self.root / 'apps' / (expected_sha256 + '.AppImage')
        if target.is_symlink():
            raise InstallError('The application must not be a symbolic link.')
        if target.exists():
            if digest(target) != expected_sha256:
                raise InstallError('The installed application checksum is incorrect.')
            return target
        temporary = target.with_suffix('.tmp')
        try:
            with Path(source).open('rb') as src, temporary.open('xb') as dst:
                shutil.copyfileobj(src, dst, 1024 * 1024)
                dst.flush()
                os.fsync(dst.fileno())
            if digest(temporary) != expected_sha256:
                raise InstallError('The downloaded application checksum is incorrect.')
            temporary.chmod(0o755)
            os.replace(temporary, target)
            sync_dir(target.parent)
            return target
        finally:
            temporary.unlink(missing_ok=True)

    def install_runtime(self, app_path, app_hash):
        """Extract the packaged AppImage runtime once under <root>/runtime for direct launch."""
        app_path = Path(app_path).resolve()
        runtime_dir = self.root / 'runtime'
        if runtime_dir.is_symlink():
            raise InstallError('Unsafe installation folder: runtime')
        stamp = runtime_dir / '.runtime-digest'
        apprun = runtime_dir / 'AppRun'
        if stamp.is_file() and apprun.is_file():
            try:
                if stamp.read_text(encoding='ascii').strip() == app_hash:
                    return True
            except OSError:
                pass
        try:
            with app_path.open('rb') as f:
                magic = f.read(4)
            if magic[:4] != b'\x7fELF' and magic[:2] != b'#!':
                return False
        except OSError:
            return False
        work_parent = self.root / '.installer-work'
        work_parent.mkdir(exist_ok=True)
        stage = Path(tempfile.mkdtemp(prefix='runtime-', dir=work_parent))
        old_dir = work_parent / ('runtime-old-' + uuid.uuid4().hex)
        try:
            proc = subprocess.run(
                [str(app_path), '--appimage-extract'],
                cwd=stage,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
                timeout=300,
            )
            extracted = stage / 'squashfs-root'
            if proc.returncode != 0 or not (extracted / 'AppRun').is_file():
                return False
            (extracted / 'AppRun').chmod((extracted / 'AppRun').stat().st_mode | 0o111)
            (extracted / '.runtime-digest').write_text(app_hash + '\n', encoding='ascii')
            if runtime_dir.exists():
                os.replace(runtime_dir, old_dir)
            try:
                os.replace(extracted, runtime_dir)
            except Exception:
                if old_dir.exists() and not runtime_dir.exists():
                    os.replace(old_dir, runtime_dir)
                raise
            sync_dir(self.root)
            return True
        except (OSError, subprocess.SubprocessError):
            return False
        finally:
            shutil.rmtree(stage, ignore_errors=True)
            shutil.rmtree(old_dir, ignore_errors=True)

    def install_runtime_dir(self, appdir, runtime_digest):
        """Copy an unpacked AppDir atomically under <root>/runtime for direct FUSE-free launch."""
        appdir = Path(appdir).resolve()
        if not re.fullmatch('[0-9a-f]{64}', runtime_digest):
            raise InstallError('Invalid runtime digest.')
        if not (appdir / 'AppRun').is_file():
            raise InstallError('Unpacked AppImage is missing AppRun.')
        runtime_dir = self.root / 'runtime'
        if runtime_dir.is_symlink():
            raise InstallError('Unsafe installation folder: runtime')
        if runtime_dir.resolve() == appdir:
            stamp = runtime_dir / '.runtime-digest'
            if not stamp.is_file() or stamp.read_text(encoding='ascii').strip() != runtime_digest:
                stamp.write_text(runtime_digest + '\n', encoding='ascii')
            return True
        stamp = runtime_dir / '.runtime-digest'
        apprun = runtime_dir / 'AppRun'
        if stamp.is_file() and apprun.is_file():
            try:
                if stamp.read_text(encoding='ascii').strip() == runtime_digest:
                    return True
            except OSError:
                pass
        work_parent = self.root / '.installer-work'
        work_parent.mkdir(exist_ok=True)
        stage = Path(tempfile.mkdtemp(prefix='runtime-', dir=work_parent))
        old_dir = work_parent / ('runtime-old-' + uuid.uuid4().hex)
        staged = stage / 'runtime'
        try:
            for dirpath, dirnames, filenames in os.walk(appdir, followlinks=False):
                dp = Path(dirpath)
                rel = dp.relative_to(appdir)
                dst_dir = staged / rel
                dst_dir.mkdir(parents=True, exist_ok=True)
                for dname in dirnames:
                    src_d = dp / dname
                    if src_d.is_symlink():
                        target = src_d.resolve()
                        if not target.is_relative_to(appdir):
                            raise InstallError(f'Unsafe symlink in unpacked AppImage: {src_d}')
                for fname in filenames:
                    src_f = dp / fname
                    dst_f = dst_dir / fname
                    if src_f.is_symlink():
                        link_target = os.readlink(src_f)
                        resolved = src_f.resolve()
                        if not resolved.is_relative_to(appdir):
                            raise InstallError(f'Unsafe symlink in unpacked AppImage: {src_f}')
                        dst_f.symlink_to(link_target)
                    else:
                        shutil.copy2(src_f, dst_f)
            (staged / 'AppRun').chmod((staged / 'AppRun').stat().st_mode | 0o111)
            bin_dir = staged / 'usr/bin'
            if bin_dir.is_dir():
                for candidate in bin_dir.iterdir():
                    if candidate.is_file() and not candidate.is_symlink() and os.access(appdir / 'usr/bin' / candidate.name, os.X_OK):
                        candidate.chmod(candidate.stat().st_mode | 0o111)
            (staged / '.runtime-digest').write_text(runtime_digest + '\n', encoding='ascii')
            if runtime_dir.exists():
                os.replace(runtime_dir, old_dir)
            try:
                os.replace(staged, runtime_dir)
            except Exception:
                if old_dir.exists() and not runtime_dir.exists():
                    os.replace(old_dir, runtime_dir)
                raise
            sync_dir(self.root)
            return True
        finally:
            shutil.rmtree(stage, ignore_errors=True)
            shutil.rmtree(old_dir, ignore_errors=True)

    def prune_old_apps(self, keep_hash=None):
        """Remove superseded AppImage copies from apps/ after a verified commit."""
        apps_dir = self.root / 'apps'
        if not apps_dir.is_dir() or apps_dir.is_symlink():
            return []
        keep_name = f'{keep_hash}.AppImage' if keep_hash else None
        removed = []
        for entry in apps_dir.iterdir():
            if entry.is_symlink() or not entry.is_file():
                continue
            if entry.suffix == '.AppImage' and entry.name != keep_name:
                entry.unlink(missing_ok=True)
                removed.append(entry.name)
        if removed:
            sync_dir(apps_dir)
        return removed

    def commit(self, token, app_hash, version, failpoint=lambda _: None, *, runtime_digest=None):
        """Caller holds lock and has verified the complete staged game build."""
        if self.journal.exists():
            raise InstallError('Recover the previous installation first.')
        work, backup, current = self._paths(token)
        if (work / '.owned').read_text(encoding='ascii') != token:
            raise InstallError('Installation workspace ownership is incorrect.')
        staged = work / 'data' / 'extracted'
        if staged.is_symlink() or not staged.is_dir() or not staged.resolve().is_relative_to(work.resolve()):
            raise InstallError('The prepared game files are missing.')
        if app_hash is not None:
            app = self.root / 'apps' / (app_hash + '.AppImage')
            if not re.fullmatch('[0-9a-f]{64}', app_hash) or app.is_symlink() or not app.is_file() or digest(app) != app_hash:
                raise InstallError('The prepared application could not be verified.')
        # User mods are separate from the original files and are retained on reinstall.
        if (current / 'mods').exists():
            if (staged / 'mods').exists():
                raise InstallError('The staged import unexpectedly contains mods.')
            if (current / 'mods').is_symlink():
                (staged / 'mods').symlink_to(os.readlink(current / 'mods'))
            else:
                shutil.copytree(current / 'mods', staged / 'mods', symlinks=True)
        # Declining a new DLC import never removes already installed add-ons.
        # A selected title replaces that whole title; unrelated titles remain.
        if (current / 'dlc').exists():
            old_dlc = current / 'dlc'
            if old_dlc.is_symlink(): raise InstallError('Installed DLC directory must not be a symbolic link.')
            for title in old_dlc.iterdir():
                target = staged / 'dlc' / title.name
                if target.exists(): continue
                if title.is_symlink() or not title.is_dir(): raise InstallError('Invalid installed DLC title directory.')
                shutil.copytree(title, target, symlinks=True)
        marker = staged / '.install-id'
        with marker.open('w', encoding='ascii') as f:
            f.write(token)
            f.flush()
            os.fsync(f.fileno())
        sync_tree(staged)
        entry = {'format': 1, 'token': token, 'app_sha256': app_hash, 'version': version}
        if runtime_digest:
            entry['runtime_digest'] = runtime_digest
        manifest = self.root / 'current.json'
        previous = json.loads(manifest.read_text(encoding='utf-8')) if manifest.exists() else None
        record = dict(entry, previous=previous)
        atomic_json(self.journal, record)
        failpoint('prepared')
        try:
            if current.exists():
                os.replace(current, backup)
                sync_dir(self.root)
                sync_dir(backup.parent)
            failpoint('old-moved')
            os.replace(staged, current)
            sync_dir(self.root)
            sync_dir(staged.parent)
            failpoint('new-moved')
            atomic_json(self.root / 'current.json', entry)
            failpoint('manifest-written')
        except Exception:
            self.recover()
            raise
        self.journal.unlink()
        sync_dir(self.root)
        return backup if backup.exists() else None

    def commit_in_place(self, app_hash, version, *, runtime_digest=None):
        """Update current.json atomically while reusing existing extracted/ in place."""
        if self.journal.exists():
            raise InstallError('Recover the previous installation first.')
        current = self.root / 'extracted'
        if current.is_symlink() or not current.is_dir():
            raise InstallError('The installed game files are missing.')
        if app_hash is not None:
            app = self.root / 'apps' / (app_hash + '.AppImage')
            if not re.fullmatch('[0-9a-f]{64}', app_hash) or app.is_symlink() or not app.is_file() or digest(app) != app_hash:
                raise InstallError('The prepared application could not be verified.')
        manifest = self.root / 'current.json'
        previous = json.loads(manifest.read_text(encoding='utf-8')) if manifest.exists() else None
        token = (previous or {}).get('token')
        if not isinstance(token, str) or not re.fullmatch('[0-9a-f]{32}', token):
            token = uuid.uuid4().hex
        entry = {'format': 1, 'token': token, 'app_sha256': app_hash, 'version': version}
        if runtime_digest:
            entry['runtime_digest'] = runtime_digest
        atomic_json(manifest, entry)
        sync_dir(self.root)
        return entry

    def recover(self):
        if not self.journal.exists():
            return 'clean'
        record = json.loads(self.journal.read_text(encoding='utf-8'))
        if record.get('format') != 1:
            raise InstallError('Unsupported installation recovery record.')
        work, backup, current = self._paths(record['token'])
        app_hash = record.get('app_sha256')
        if app_hash is not None:
            if not isinstance(app_hash, str) or not re.fullmatch('[0-9a-f]{64}', app_hash):
                raise InstallError('Invalid application in the recovery record.')
            app = self.root / 'apps' / (app_hash + '.AppImage')
            app_ok = app.is_file() and not app.is_symlink() and digest(app) == app_hash
        else:
            app_ok = True
        marker = current / '.install-id'
        is_new = marker.is_file() and not marker.is_symlink() and marker.read_text(encoding='ascii') == record['token']
        if is_new and app_ok:
            atomic_json(self.root / 'current.json', {k: v for k, v in record.items() if k != 'previous'})
            result = 'completed'
        elif is_new and backup.is_dir():
            failed = backup.with_name('failed-' + record['token'])
            if failed.exists():
                raise InstallError('Recovery copies already exist; nothing was removed.')
            os.replace(current, failed)
            os.replace(backup, current)
            if record.get('previous') is not None:
                atomic_json(self.root / 'current.json', record['previous'])
            else:
                (self.root / 'current.json').unlink(missing_ok=True)
            sync_dir(self.root)
            sync_dir(backup.parent)
            result = 'restored'
        elif not current.exists() and backup.is_dir():
            os.replace(backup, current)
            sync_dir(self.root)
            result = 'restored'
        elif current.exists() and not is_new:
            result = 'preserved'
        elif not current.exists() and not backup.exists():
            result = 'not-installed'
        else:
            raise InstallError('Recovery needs attention; all copies were preserved.')
        self.journal.unlink()
        sync_dir(self.root)
        return result

    def cleanup_workspace(self, token):
        work, _, _ = self._paths(token)
        if self.journal.exists():
            raise InstallError('Recover the installation before removing temporary files.')
        if work.exists():
            if (work / '.owned').read_text(encoding='ascii') != token:
                raise InstallError('Refusing to remove an unowned workspace.')
            shutil.rmtree(work)

