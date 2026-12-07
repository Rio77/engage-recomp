#!/usr/bin/env python3
"""Engage Recomp installation and launch frontend. SPDX-License-Identifier: MIT"""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import argparse
import ctypes
import fcntl
import json
import os
import re
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import textwrap
import time
import traceback
import urllib.error
import urllib.parse
import urllib.request
import uuid
import zipfile
from engage_build import (GAMELIB_ID, build, build_modlib, compiled_hooks, has_cobalt_mod,
                          missing_code_patches, reusable_gamelib, save_incremental_cache)
from install_core import Installation, atomic_json, digest, sync_dir
from processes import stop_session

VERSION = '0.3.10'
BUNDLE = Path(__file__).resolve().parents[2] / 'bin'
ES = os.environ.get('LANG', '').startswith('es')
SHADER_CACHE_RESERVE = 512 * 1024**2
MAX_SHADER_CRASH_RETRIES = 3
COBALT_RELEASE_API = 'https://api.github.com/repos/Raytwo/Cobalt/releases/latest'
COBALT_ALLOWED_HOSTS = frozenset({
    'api.github.com',
    'github.com',
    'objects.githubusercontent.com',
    'release-assets.githubusercontent.com',
})
# Only the files Engage Recomp actually uses from Raytwo/Cobalt's release.zip
# (atmosphere/.../main.npdm is Switch Atmosphere metadata unused by the native port).
COBALT_REQUIRED_FILES = (
    'atmosphere/contents/0100A6301214E000/exefs/subsdk9',
    'engage/cobalt/cache.lut',
)
COBALT_MAX_ZIP_BYTES = 64 * 1024 * 1024


def tr(es, en): return es if ES else en


def dialog(*args, title='Engage Recomp'):
    environment = dict(os.environ, QT_SCALE_FACTOR='1', QT_AUTO_SCREEN_SCALE_FACTOR='0')
    return subprocess.run(['kdialog', '--title', title, '--icon', str(BUNDLE / 'icon.png'),
        *map(str, args)], text=True, stdout=subprocess.PIPE, env=environment)


def choose(text, default):
    result = dialog('--getexistingdirectory', default, title=text)
    if result.returncode: raise KeyboardInterrupt
    return Path(result.stdout.strip()).resolve()


def choose_dlc(default):
    result = dialog('--yesnocancel', tr('¿Instalar DLC extraídos de Engage? Seleccioná una carpeta con subcarpetas ID/romfs. Los DLC existentes se conservan.',
        'Install extracted Engage DLC? Select a folder containing ID/romfs subfolders. Existing DLC is preserved.'),
        '--yes-label', tr('Instalar DLC', 'Install DLC'), '--no-label', tr('Sin DLC nuevos', 'No new DLC'))
    if result.returncode == 1: return None
    if result.returncode != 0: raise KeyboardInterrupt
    return choose(tr('Carpeta de DLC: ID/romfs', 'DLC folder: ID/romfs'), default)


def _find_existing_cobalt_dir(mods_dir: Path) -> Path | None:
    """Return an existing Cobalt folder under mods_dir (active or dot-disabled), or None."""
    if not mods_dir.is_dir():
        return None
    subsdk_rel = Path(COBALT_REQUIRED_FILES[0])
    for entry in sorted(mods_dir.iterdir(), key=lambda p: p.name.lower()):
        if entry.name in ('.', '..') or entry.name.startswith('.Cobalt.installing'):
            continue
        if entry.is_dir() and (entry / subsdk_rel).is_file():
            return entry
    return None


def choose_cobalt(mods_dir: Path) -> bool:
    existing = _find_existing_cobalt_dir(mods_dir)
    if existing is not None:
        result = dialog(
            '--yesnocancel',
            tr(
                f'Se detectó Cobalt en mods/{existing.name}. ¿Querés descargar e instalar la última versión oficial '
                'desde GitHub (Raytwo/Cobalt)? Solo se copiarán los archivos necesarios (subsdk9 y cache.lut).',
                f'An existing Cobalt installation was found in mods/{existing.name}. Download and install the latest '
                'official release from GitHub (Raytwo/Cobalt)? Only the required files (subsdk9 and cache.lut) will be installed.',
            ),
            '--yes-label', tr('Actualizar Cobalt', 'Update Cobalt'),
            '--no-label', tr('Conservar actual', 'Keep current'),
        )
    else:
        result = dialog(
            '--yesnocancel',
            tr(
                '¿Descargar e instalar Cobalt Mod Loader desde su repositorio oficial (Raytwo/Cobalt)? '
                'Permite usar mods de Cobalt en Engage Recomp. Solo se instalarán los archivos necesarios (subsdk9 y cache.lut).',
                'Download and install Cobalt Mod Loader from its official repository (Raytwo/Cobalt)? '
                'Enables Cobalt mods in Engage Recomp. Only the required files (subsdk9 and cache.lut) will be installed.',
            ),
            '--yes-label', tr('Instalar Cobalt', 'Install Cobalt'),
            '--no-label', tr('Sin Cobalt', 'Skip Cobalt'),
        )
    if result.returncode == 1:
        return False
    if result.returncode != 0:
        raise KeyboardInterrupt
    return True


def _validate_https_host(url: str) -> None:
    parsed = urllib.parse.urlparse(url)
    host = (parsed.hostname or '').lower()
    if parsed.scheme != 'https' or host not in COBALT_ALLOWED_HOSTS:
        raise ValueError(f'Refusing untrusted Cobalt download URL: {url}')


def fetch_cobalt_release_url(api_url: str = COBALT_RELEASE_API, timeout: float = 30.0) -> tuple[str, str]:
    """Query Raytwo/Cobalt latest GitHub release and return (tag_name, zip_download_url)."""
    _validate_https_host(api_url)
    req = urllib.request.Request(
        api_url,
        headers={
            'Accept': 'application/vnd.github+json',
            'User-Agent': f'Engage-Recomp/{VERSION}',
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        data = json.loads(resp.read(1024 * 1024).decode('utf-8'))
    tag = str(data.get('tag_name') or 'latest')
    assets = data.get('assets') or []
    chosen = None
    for asset in assets:
        name = str(asset.get('name') or '')
        url = str(asset.get('browser_download_url') or '')
        if name.lower() == 'release.zip' and url:
            chosen = url
            break
    if not chosen:
        for asset in assets:
            name = str(asset.get('name') or '')
            url = str(asset.get('browser_download_url') or '')
            if name.lower().endswith('.zip') and url:
                chosen = url
                break
    if not chosen:
        raise RuntimeError('No release .zip asset found in Raytwo/Cobalt latest release')
    _validate_https_host(chosen)
    return tag, chosen


def install_cobalt_from_zip(zip_path: Path, mods_dir: Path) -> Path:
    """Extract only the Cobalt files used by Engage Recomp (subsdk9 and cache.lut) into mods/Cobalt."""
    payloads: dict[str, bytes] = {}
    with zipfile.ZipFile(zip_path, 'r') as zf:
        by_norm: dict[str, zipfile.ZipInfo] = {}
        for info in zf.infolist():
            if info.is_dir():
                continue
            norm = info.filename.replace('\\', '/').lstrip('/')
            if norm.startswith('__MACOSX/') or '..' in Path(norm).parts:
                continue
            by_norm[norm.lower()] = info
        for rel in COBALT_REQUIRED_FILES:
            info = by_norm.get(rel.lower())
            if info is None:
                raise ValueError(f'Cobalt release archive is missing required file: {rel}')
            if info.file_size <= 0 or info.file_size > COBALT_MAX_ZIP_BYTES:
                raise ValueError(f'Unexpected size for {rel} in Cobalt archive: {info.file_size}')
            with zf.open(info, 'r') as stream:
                raw = stream.read(COBALT_MAX_ZIP_BYTES + 1)
            if len(raw) > COBALT_MAX_ZIP_BYTES or not raw:
                raise ValueError(f'Invalid payload size for {rel} in Cobalt archive')
            payloads[rel] = raw

    subsdk = payloads[COBALT_REQUIRED_FILES[0]]
    if len(subsdk) < 0x60 or subsdk[:4] != b'NSO0':
        raise ValueError('Cobalt subsdk9 in release archive is not a valid NSO0 binary')

    mods_dir.mkdir(parents=True, exist_ok=True)
    target = mods_dir / 'Cobalt'
    stage = mods_dir / f'.Cobalt.installing.{os.getpid()}.{uuid.uuid4().hex[:8]}'
    backup = mods_dir / f'.Cobalt.backup.{os.getpid()}.{uuid.uuid4().hex[:8]}'
    prev = _find_existing_cobalt_dir(mods_dir)
    moved_prev: tuple[Path, Path] | None = None
    try:
        stage.mkdir(parents=True, exist_ok=False)
        for rel, data in payloads.items():
            dst = stage / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            with dst.open('wb') as out:
                out.write(data)
                out.flush()
                os.fsync(out.fileno())
            dst.chmod(0o644)
        if prev is not None and prev.exists():
            os.replace(prev, backup)
            moved_prev = (prev, backup)
        if target.exists() or target.is_symlink():
            if target.is_symlink() or target.is_file():
                target.unlink()
            else:
                shutil.rmtree(target)
        os.replace(stage, target)
        sync_dir(mods_dir)
    except Exception:
        shutil.rmtree(stage, ignore_errors=True)
        if moved_prev is not None and moved_prev[1].exists() and not moved_prev[0].exists():
            try:
                os.replace(moved_prev[1], moved_prev[0])
            except OSError:
                pass
        raise
    else:
        if moved_prev is not None and moved_prev[1].exists():
            if moved_prev[1].is_symlink() or moved_prev[1].is_file():
                moved_prev[1].unlink(missing_ok=True)
            else:
                shutil.rmtree(moved_prev[1], ignore_errors=True)
    return target


def download_and_install_cobalt(mods_dir: Path, *, api_url: str = COBALT_RELEASE_API, timeout: float = 60.0) -> tuple[str, Path]:
    """Download Raytwo/Cobalt latest release zip and install only the files required by Engage Recomp."""
    tag, url = fetch_cobalt_release_url(api_url=api_url, timeout=min(timeout, 30.0))
    req = urllib.request.Request(url, headers={'User-Agent': f'Engage-Recomp/{VERSION}'})
    fd, tmp_name = tempfile.mkstemp(prefix='engage-cobalt-', suffix='.zip')
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, 'wb') as out, urllib.request.urlopen(req, timeout=timeout) as resp:
            final_url = resp.geturl()
            if final_url:
                _validate_https_host(final_url)
            total = 0
            while True:
                chunk = resp.read(256 * 1024)
                if not chunk:
                    break
                total += len(chunk)
                if total > COBALT_MAX_ZIP_BYTES:
                    raise ValueError('Cobalt release archive exceeds maximum allowed size')
                out.write(chunk)
        installed = install_cobalt_from_zip(tmp_path, mods_dir)
        return tag, installed
    finally:
        tmp_path.unlink(missing_ok=True)


def validate_dlc(source):
    if source.is_symlink() or not source.is_dir(): raise ValueError('Expected a DLC directory, without symbolic links')
    candidates = [source] if re.fullmatch(r'[0-9a-fA-F]{16}', source.name) else list(source.iterdir())
    imports = []
    seen = set()
    for folder in sorted(candidates):
        if folder.name.startswith('.'): continue
        if not re.fullmatch(r'[0-9a-fA-F]{16}', folder.name): raise ValueError('Expected DLC title ID folder: ' + str(folder))
        ident = int(folder.name, 16)
        if ident & ~0xfff != 0x0100A6301214F000 or not ident & 0xfff:
            raise ValueError('DLC does not belong to Engage: ' + folder.name)
        if ident in seen: raise ValueError('Duplicate DLC title ID: ' + folder.name)
        seen.add(ident)
        romfs = folder / 'romfs'
        # Some extraction tools place the RomFS payload directly under its title ID.
        if not romfs.exists() and not romfs.is_symlink(): romfs = folder
        if folder.is_symlink() or romfs.is_symlink() or not romfs.is_dir(): raise ValueError('Missing DLC romfs: ' + str(folder))
        content = list(romfs.rglob('*'))
        if any(p.is_symlink() or not (p.is_file() or p.is_dir()) for p in content):
            raise ValueError('DLC must contain regular files without symbolic links')
        if any(p.suffix.lower() in ('.nca', '.nsp', '.xci') or p.name == 'exefs' for p in content):
            raise ValueError('Select extracted DLC RomFS, not an encrypted container or ExeFS')
        # Entitlement-only DLC can be a zero-byte e0/h0 marker. A directory with
        # regular files is valid even when the total payload size is zero.
        if not any(p.is_file() for p in content): raise ValueError('Empty DLC romfs: ' + str(folder))
        imports.append((f'{ident:016X}', romfs))
    if not imports or len(imports) > 64: raise ValueError('Expected 1 to 64 extracted Engage DLC folders')
    return imports


_FICLONE = 0x40049409


def _fast_copy_file(src: Path, dst: Path):
    try:
        sfd = os.open(src, os.O_RDONLY)
        try:
            dfd = os.open(dst, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
            try:
                fcntl.ioctl(dfd, _FICLONE, sfd)
                return
            except OSError:
                pass
            finally:
                os.close(dfd)
        finally:
            os.close(sfd)
    except OSError:
        pass
    shutil.copyfile(src, dst)


def _copy_tree_parallel(src: Path, dst: Path):
    dst.mkdir(parents=True, exist_ok=True)
    files = []
    stack = [(src, dst)]
    while stack:
        cur_s, cur_d = stack.pop()
        with os.scandir(cur_s) as it:
            for entry in it:
                if entry.is_symlink():
                    raise ValueError('Game dump must not contain symbolic links')
                target = cur_d / entry.name
                if entry.is_dir(follow_symlinks=False):
                    target.mkdir(parents=True, exist_ok=True)
                    stack.append((Path(entry.path), target))
                elif entry.is_file(follow_symlinks=False):
                    files.append((Path(entry.path), target))
    if not files:
        return
    workers = min(8, os.cpu_count() or 4)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        futures = [pool.submit(_fast_copy_file, s, d) for s, d in files]
        for f in futures:
            f.result()


def _scan_no_symlinks_bytes(root: Path) -> int:
    total = 0
    stack = [root]
    while stack:
        cur = stack.pop()
        with os.scandir(cur) as it:
            for entry in it:
                if entry.is_symlink():
                    raise ValueError('Game dump must not contain symbolic links')
                if entry.is_dir(follow_symlinks=False):
                    stack.append(Path(entry.path))
                elif entry.is_file(follow_symlinks=False):
                    total += entry.stat(follow_symlinks=False).st_size
    return total


def copy_dlc(imports, target):
    for ident, romfs in imports:
        _copy_tree_parallel(romfs, target / ident / 'romfs')


def validate(exefs, romfs):
    for name, ident in [('main', '8c08b9719e085f91847b5e0f935d9488'),
                        ('sdk', '56ec24747ec9e7f19b3efb062483a19d1da091a8'),
                        ('subsdk0', 'bffed55ea46c1b48ddeabcacdfbf81bf418125ac')]:
        with (exefs / name).open('rb') as file: header = file.read(256)
        if len(header) < 256 or header[:4] != b'NSO0' or not header[64:96].hex().startswith(ident):
            raise ValueError('Engage 2.0.0 ExeFS required: ' + name)
    if not romfs.is_dir() or not any(romfs.iterdir()): raise ValueError('Empty RomFS')
    for name in ('Data/Managed', 'Data/StreamingAssets'):
        if not (romfs / name).is_dir(): raise ValueError('Expected complete Engage RomFS: ' + name)
    for name in ('Data/data.unity3d', 'Data/Managed/Metadata/global-metadata.dat'):
        if not (romfs / name).is_file(): raise ValueError('Missing base game data: ' + name)
    total = 0
    for root in (exefs, romfs):
        total += _scan_no_symlinks_bytes(root)
    return total


def launchers(root, app):
    icon = root / 'engage.png'
    shutil.copy2(BUNDLE / 'icon.png', icon)
    wrapper = root / 'run_appimage.py'
    shutil.copy2(Path(__file__).with_name('run_appimage.py'), wrapper)
    for name, mode in [('Engage Recomp', '--play')]:
        # Shell arguments are quoted independently; paths with spaces remain intact.
        script = root / (name.replace(' ', '-') + '.sh')
        script.write_text('#!/bin/sh\nexec ' +
            shlex.join(['python3', str(wrapper), str(app), '--root', str(root), mode]) + '\n')
        script.chmod(0o755)
        desktop = root / (name.replace(' ', '-') + '.desktop')
        def esc(value): return str(value).replace('\\', '\\\\').replace('"', '\\"').replace('`', '\\`').replace('$', '\\$')
        desktop.write_text('[Desktop Entry]\nType=Application\nName=' + name + '\nExec="' + esc(script) +
            '"\nIcon=' + str(icon) + '\nTerminal=false\nCategories=Game;\n')
    # Wayland compositors resolve a window icon through its application ID;
    # SDL_SetWindowIcon alone is insufficient there. Match SDL_APP_ID below.
    applications = Path.home() / '.local/share/applications'
    applications.mkdir(parents=True, exist_ok=True)
    registered = applications / 'engage-recomp.desktop'
    registered.write_text((root / 'Engage-Recomp.desktop').read_text() + 'StartupWMClass=engage-recomp\n')


class _KDialogProgress:
    """Thin wrapper over KDialog --progressbar + qdbus for cancellable steps."""

    def __init__(self, initial_text, log_path=None):
        self.qdbus = shutil.which('qdbus6') or shutil.which('qdbus')
        self.log_path = log_path
        self.handle = dialog('--progressbar', textwrap.fill(initial_text, 72), '100').stdout.strip()
        if self.handle and self.qdbus:
            subprocess.run([self.qdbus, *shlex.split(self.handle), 'showCancelButton', 'true'], capture_output=True)

    def was_cancelled(self):
        if not (self.handle and self.qdbus):
            return False
        res = subprocess.run([self.qdbus, *shlex.split(self.handle), 'wasCancelled'], capture_output=True, text=True)
        return res.returncode != 0 or res.stdout.strip() == 'true'

    def update(self, label, percent=None):
        if not (self.handle and self.qdbus):
            return
        text = textwrap.fill(label[:240], 72)
        if self.log_path:
            text += '\n' + textwrap.fill(str(self.log_path), 72)
        subprocess.run([self.qdbus, *shlex.split(self.handle), 'setLabelText', text], capture_output=True)
        if percent is not None:
            val = max(0, min(100, int(percent)))
            subprocess.run([self.qdbus, *shlex.split(self.handle), 'Set', '', 'value', str(val)], capture_output=True)

    def close(self):
        if self.handle and self.qdbus:
            subprocess.run([self.qdbus, *shlex.split(self.handle), 'close'], capture_output=True)
        self.handle = ''


def find_shader_prep_dir():
    """Locate offline shader extraction scripts and NX Native metadata TSVs."""
    candidates = [
        Path(__file__).with_name('shader_prep'),
        Path(__file__).resolve().parents[1] / 'shader_prep',
    ]
    for cand in candidates:
        if (cand / 'engage_shader_extract.py').is_file() and (cand / 'data/0100A6301214E000/shader_map.tsv').is_file():
            return cand
    return None


def read_vk_pipeline_uuid(cache_dir: Path) -> str:
    """Read vendor:device:pipelineCacheUUID from cache/vk_pipelines.bin header."""
    p = cache_dir / 'vk_pipelines.bin'
    if not p.is_file():
        return ''
    try:
        hdr = p.read_bytes()[:32]
        if len(hdr) < 32:
            return ''
        hsize, hver, vendor, device = struct.unpack_from('<4I', hdr, 0)
        if hsize < 32 or hver != 1:
            return ''
        return f'{vendor:08x}:{device:08x}:{hdr[16:32].hex()}'
    except OSError:
        return ''


def parse_progress_line(text: str) -> dict[str, str]:
    out = {}
    for tok in text.strip().split():
        if '=' in tok:
            k, v = tok.split('=', 1)
            out[k] = v
    return out


def is_shader_prep_current(root: Path, app_sha256: str, bin_sha256: str) -> bool:
    """Return True only if prepared caches & driver pipeline UUID match current binaries."""
    cache = root / 'cache'
    meta_path = cache / 'prepare-meta.json'
    if not meta_path.is_file():
        return False
    if not ((cache / 'warm.bin').is_file() and (cache / 'vk_pipelines.bin').is_file()
            and (cache / 'xlat').is_dir() and (cache / 'spirv').is_dir()):
        return False
    try:
        meta = json.loads(meta_path.read_text(encoding='utf-8'))
    except (OSError, json.JSONDecodeError):
        return False
    if meta.get('format') != 1 or meta.get('status') != 'complete':
        return False
    if meta.get('bin_sha256') != bin_sha256:
        return False
    if app_sha256 and meta.get('app_sha256') != app_sha256:
        return False
    vk_uuid = read_vk_pipeline_uuid(cache)
    return bool(vk_uuid) and meta.get('vk_pipeline_uuid') == vk_uuid


def _mesa_cache_env(root: Path, base_env: dict[str, str] | None = None) -> dict[str, str]:
    env = dict(os.environ if base_env is None else base_env)
    if env.get('ENGAGE_ALLOW_FOSSILIZE') != '1':
        env.setdefault('DISABLE_VK_LAYER_VALVE_steam_fossilize_1', '1')
    if env.get('ENGAGE_MESA_CACHE_OVERRIDE') == '0':
        return env
    if env.get('MESA_SHADER_CACHE_DISABLE') in ('1', 'true'):
        return env
    for key in ('MESA_GLSL_CACHE_DIR', 'MESA_DISK_CACHE_READ_ONLY_FOZ_DBS',
                'MESA_DISK_CACHE_READ_ONLY_FOZ_DBS_DYNAMIC_LIST', 'MESA_DISK_CACHE_COMBINE_RW_WITH_RO_FOZ'):
        env.pop(key, None)
    mesa_dir = root / 'cache/mesa_cache'
    mesa_dir.mkdir(parents=True, exist_ok=True)
    env['MESA_SHADER_CACHE_DIR'] = str(mesa_dir)
    env['MESA_DISK_CACHE_SINGLE_FILE'] = '0'
    env.setdefault('MESA_SHADER_CACHE_MAX_SIZE', '2G')
    return env


def _append_log(log_path: Path | None, line: str):
    if not log_path:
        return
    with log_path.open('a', encoding='utf-8') as f:
        f.write(line.rstrip('\n') + '\n')


def _format_shader_progress(prog: dict[str, str]):
    phase = prog.get('phase', 'shaders')
    if phase == 'pipelines':
        done = int(prog.get('pso_done', prog.get('done', '0')))
        total = max(1, int(prog.get('pso_total', prog.get('total', '1'))))
        pct = 75 + (25 * done) // total
        return tr(f'Precalentando pipelines ({done}/{total})…', f'Prewarming pipelines ({done}/{total})…'), pct
    done = int(prog.get('done', '0'))
    total = max(1, int(prog.get('total', '1')))
    pct = (75 * done) // total
    return tr(f'Preparando shaders ({done}/{total})…', f'Preparing shaders ({done}/{total})…'), pct


def prepare_shaders_step(root: Path, app_path: Path | None = None, interactive: bool = True,
                         force: bool = False, log_path: Path | None = None, jobs: int | None = None,
                         bundle_dir: Path | None = None, shader_prep_dir: Path | None = None,
                         on_progress=None, cancel_check=None) -> str:
    """Extract local game shaders and run headless Vulkan pre-compilation.

    Returns 'skipped', 'complete', 'cancelled', or 'failed'.
    Never deletes already-generated cache/ artifacts on cancel or failure.
    """
    bundle = bundle_dir or BUNDLE
    engage_bin = bundle / 'engage-recomp'
    prep_dir = shader_prep_dir or find_shader_prep_dir()
    extracted = root / 'extracted'
    cache_dir = root / 'cache'
    cache_dir.mkdir(parents=True, exist_ok=True)
    log_target = log_path or (cache_dir / 'shader-prepare.log')

    if not engage_bin.is_file() or prep_dir is None or not (extracted / 'exefs').is_dir() or not (extracted / 'romfs').is_dir():
        _append_log(log_target, '[prepare] missing binary, shader_prep data, or extracted game files')
        return 'failed'

    app_sha256 = digest(app_path) if (app_path and app_path.is_file()) else ''
    bin_sha256 = digest(engage_bin)
    if not force and is_shader_prep_current(root, app_sha256, bin_sha256):
        _append_log(log_target, '[prepare] existing shader cache is up to date; skipping')
        return 'skipped'

    work_parent = root / '.installer-work'
    work_parent.mkdir(parents=True, exist_ok=True)
    prep_work = work_parent / ('shader-prep-' + uuid.uuid4().hex[:12])
    prep_work.mkdir()
    seed_path = prep_work / 'shader-seed.bin'
    prog_path = prep_work / 'shader-progress.txt'

    ui = _KDialogProgress(tr('Extrayendo shaders del juego…', 'Extracting game shaders…'), log_target) if interactive else None

    def cancelled():
        return (cancel_check() if cancel_check else False) or (ui.was_cancelled() if ui else False)

    def notify(msg, pct):
        if ui:
            ui.update(msg, pct)
        if on_progress:
            on_progress(msg, pct)

    prep_env = _mesa_cache_env(root)

    def run_monitored(cmd, poll_cb):
        with log_target.open('a', encoding='utf-8') as stream:
            proc = subprocess.Popen(cmd, cwd=root, env=prep_env, stdout=stream, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                while proc.poll() is None:
                    if cancelled():
                        stop_session(proc)
                        return None
                    poll_cb()
                    time.sleep(0.25)
                poll_cb()
                return proc.returncode
            finally:
                if proc.poll() is None:
                    stop_session(proc)

    try:
        notify(tr('Extrayendo shaders del juego…', 'Extracting game shaders…'), 0)
        extract_cmd = [
            sys.executable,
            str(prep_dir / 'engage_shader_extract.py'),
            '--exefs', str(extracted / 'exefs'),
            '--romfs', str(extracted / 'romfs'),
            '--data', str(prep_dir / 'data/0100A6301214E000'),
            '--out', str(seed_path),
        ]
        rc = run_monitored(extract_cmd, lambda: None)
        if rc is None:
            return 'cancelled'
        if rc != 0 or not seed_path.is_file():
            _append_log(log_target, f'[prepare] shader extraction exited with {rc}')
            return 'failed'

        prep_cmd = [
            str(engage_bin),
            '--data-root', str(root),
            '--prepare-shaders', str(seed_path),
            '--progress-file', str(prog_path),
        ]
        if jobs:
            prep_cmd += ['--jobs', str(jobs)]

        final_prog = {}

        def poll_prepare():
            nonlocal final_prog
            if not prog_path.is_file():
                return
            try:
                parsed = parse_progress_line(prog_path.read_text(encoding='utf-8'))
            except OSError:
                return
            if parsed:
                final_prog = parsed
                msg, pct = _format_shader_progress(parsed)
                notify(msg, pct)

        for attempt in range(MAX_SHADER_CRASH_RETRIES + 1):
            rc = run_monitored(prep_cmd, poll_prepare)
            if rc is None:
                return 'cancelled'
            if rc == 0:
                break
            journal_left = (cache_dir / 'prepare-journal.bin').is_file()
            _append_log(log_target, f'[prepare] attempt {attempt + 1} failed (rc={rc}, journal={journal_left})')
            if not journal_left or attempt >= MAX_SHADER_CRASH_RETRIES:
                return 'failed'

        vk_uuid = read_vk_pipeline_uuid(cache_dir)
        meta = {
            'format': 1,
            'status': 'complete',
            'app_sha256': app_sha256,
            'bin_sha256': bin_sha256,
            'vk_pipeline_uuid': vk_uuid,
            'summary': final_prog,
            'completed_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
        }
        atomic_json(cache_dir / 'prepare-meta.json', meta)
        notify(tr('Preparación de shaders completada.', 'Shader preparation complete.'), 100)
        return 'complete'
    finally:
        if ui:
            ui.close()
        shutil.rmtree(prep_work, ignore_errors=True)


def prepare_shaders_cli(args):
    installation = Installation(args.root or Path.home() / 'Games/Engage-Recomp')
    app_arg = os.environ.get('APPIMAGE') or args.appimage
    app_path = Path(app_arg).resolve() if app_arg else None
    with installation.lock():
        installation.recover()
        extracted = installation.root / 'extracted'
        if not (extracted / 'exefs').is_dir() or not (extracted / 'romfs').is_dir():
            raise ValueError(tr('Primero ejecutá el instalador para esta carpeta.', 'Run the installer for this folder first.'))
        current = installation.root / 'current.json'
        if app_path is None and current.is_file():
            info = json.loads(current.read_text(encoding='utf-8'))
            cand = installation.root / 'apps' / (info.get('app_sha256', '') + '.AppImage')
            if cand.is_file():
                app_path = cand
        status = prepare_shaders_step(
            installation.root,
            app_path=app_path,
            interactive=not args.noninteractive,
            force=args.force,
            log_path=installation.root / 'installation.log',
        )
        if status == 'cancelled':
            raise KeyboardInterrupt
        if status == 'failed':
            raise RuntimeError('Shader preparation failed. See ' + str(installation.root / 'installation.log'))


def install(args):
    root = args.root or Path.home() / 'Games/Engage-Recomp'
    if not args.exefs:
        result = dialog('--inputbox', tr('Carpeta de instalación', 'Installation folder'), root)
        if result.returncode: return
        root = Path(result.stdout.strip()).expanduser()
    if root.exists() and any(root.iterdir()) and not (root / 'current.json').is_file() and not (root / '.installer-work').is_dir():
        raise ValueError('Choose an empty dedicated installation folder')
    exefs = args.exefs or choose('ExeFS — Engage 2.0.0', Path.home())
    romfs = args.romfs or choose('RomFS — Engage 2.0.0', exefs.parent)
    base_bytes = validate(exefs, romfs)
    dlc = args.dlc
    if not dlc and not args.no_dlc and not args.noninteractive: dlc = choose_dlc(exefs.parent)
    imports = validate_dlc(dlc) if dlc else []
    want_cobalt = bool(getattr(args, 'cobalt', False))
    if not want_cobalt and not getattr(args, 'no_cobalt', False) and not args.noninteractive:
        want_cobalt = choose_cobalt(root / 'mods')
    if not isinstance(base_bytes, int):
        base_bytes = _scan_no_symlinks_bytes(exefs) + _scan_no_symlinks_bytes(romfs)
    dlc_folders = [folder for _, folder in imports]
    sources = [exefs, romfs] + dlc_folders
    if any(root.resolve().is_relative_to(folder.resolve()) or folder.resolve().is_relative_to(root.resolve()) for folder in sources):
        raise ValueError('The installation folder must be outside your source dump')
    parent = next(path for path in (root, *root.parents) if path.exists())
    dlc_bytes = sum(_scan_no_symlinks_bytes(folder) for folder in dlc_folders)
    required = base_bytes + dlc_bytes + 8 * 1024**3 + SHADER_CACHE_RESERVE
    if shutil.disk_usage(parent).free < required:
        raise ValueError(tr('Espacio libre insuficiente para copiar y compilar: ',
            'Insufficient free space to copy and compile: ') + str(round(required / 1024**3, 1)) + ' GiB')
    app = Path(os.environ.get('APPIMAGE') or args.appimage or '').resolve()
    if not app.is_file(): raise ValueError('Run the packaged AppImage to install')
    installation = Installation(root)
    with installation.lock():
        installation.recover()
        cobalt_installed_tag = None
        if want_cobalt:
            cprog = _KDialogProgress(tr('Descargando e instalando Cobalt (Raytwo/Cobalt)…',
                                        'Downloading and installing Cobalt (Raytwo/Cobalt)…')) if not args.noninteractive else None
            try:
                cobalt_installed_tag, _ = download_and_install_cobalt(installation.root / 'mods')
                (installation.root / 'cache/cobalt-needs.txt').unlink(missing_ok=True)
            except (OSError, ValueError, RuntimeError, urllib.error.URLError, zipfile.BadZipFile) as err:
                if cprog:
                    cprog.close()
                    cprog = None
                if args.noninteractive:
                    raise RuntimeError(f'Cobalt download/install failed: {err}') from err
                cont = dialog(
                    '--warningyesno',
                    tr(
                        f'No se pudo descargar/instalar Cobalt ({err}). ¿Querés continuar la instalación sin Cobalt?',
                        f'Could not download/install Cobalt ({err}). Continue installing without Cobalt?',
                    ),
                    '--yes-label', tr('Continuar sin Cobalt', 'Continue without Cobalt'),
                    '--no-label', tr('Cancelar', 'Cancel'),
                )
                if cont.returncode != 0:
                    raise KeyboardInterrupt
            finally:
                if cprog:
                    cprog.close()
        token, workspace = installation.workspace()
        staged = workspace / 'data/extracted'
        staged.mkdir()
        log = installation.root / 'installation.log'
        # Builder runs in an independent session, so cancellation can reap its compiler children.
        command = [sys.executable, str(Path(__file__).resolve()), '--worker', str(workspace),
                   '--exefs', str(exefs), '--romfs', str(romfs)]
        if dlc: command += ['--dlc', str(dlc)]
        cheats_file, mods_dir = installation.root / 'cheats.txt', installation.root / 'mods'
        if cheats_file.is_file():
            command += ['--cheats', str(cheats_file)]
        if mods_dir.is_dir():
            command += ['--mods', str(mods_dir)]
        # The same game library (GAMELIB_ID) is kept whatever the cheats and code mods: what they need beyond what
        # it has compiled in is added afterwards by an incremental rebuild (only the code they touch).
        existing_lib = installation.root / 'extracted/engagegame.so'
        reused = not args.force and reusable_gamelib(existing_lib)
        if reused:
            command += ['--reuse-gamelib', str(existing_lib)]
        with log.open('w') as stream:
            process = subprocess.Popen(command, stdout=stream, stderr=subprocess.STDOUT, start_new_session=True)
            progress = None
            qdbus = shutil.which('qdbus6') or shutil.which('qdbus')
            if not args.noninteractive:
                message = tr('Preparando y compilando. Puede tardar bastante. Registro: ',
                    'Preparing and compiling. This can take a long time. Log: ') + str(log)
                progress = dialog('--progressbar', textwrap.fill(message, 72), '0').stdout.strip()
                if progress and qdbus:
                    subprocess.run([qdbus, *shlex.split(progress), 'showCancelButton', 'true'], capture_output=True)
            try:
                while process.poll() is None:
                    if progress and qdbus:
                        cancelled = subprocess.run([qdbus, *shlex.split(progress), 'wasCancelled'], capture_output=True, text=True)
                        if cancelled.returncode or cancelled.stdout.strip() == 'true': raise KeyboardInterrupt
                        with log.open('rb') as tail:
                            tail.seek(max(0, log.stat().st_size - 1024))
                            lines = tail.read().decode(errors='replace').splitlines()
                        label = (lines[-1][:240] if lines else tr('Copiando archivos…', 'Copying files…'))
                        subprocess.run([qdbus, *shlex.split(progress), 'setLabelText',
                            textwrap.fill(label, 72) + '\n' + textwrap.fill(str(log), 72)], capture_output=True)
                    time.sleep(1)
                if process.returncode: raise RuntimeError('Compilation failed. See ' + str(log))
            finally:
                if process.poll() is None:
                    stop_session(process)
                if progress and qdbus: subprocess.run([qdbus, *shlex.split(progress), 'close'], capture_output=True)
        app_hash = digest(app)
        stored = installation.add_app(app, app_hash)
        installation.install_runtime(stored, app_hash)
        installation.commit(token, digest(stored), VERSION)
        compile_dir = workspace / 'compile'
        if compile_dir.is_dir():
            save_incremental_cache(compile_dir, installation.root / 'cache/gamelib-build')
        launchers(installation.root, stored)
        installation.cleanup_workspace(token)
        extracted = installation.root / 'extracted'
        cobalt_needs = installation.root / 'cache/cobalt-needs.txt'
        need_rebuild = False
        if reused:
            try:
                missing = missing_code_patches(extracted / 'engagegame.so', extracted / 'exefs/main',
                                               cheats_file, mods_dir, cobalt_needs=cobalt_needs)
            except (OSError, ValueError) as error:
                missing = ['(' + str(error) + ')']
            if missing:
                with log.open('a') as stream:
                    stream.write('Code patches not compiled in yet: ' + ', '.join(missing) + '\n')
                need_rebuild = True
        if not need_rebuild and has_cobalt_mod(mods_dir) and (cobalt_installed_tag is not None or not cobalt_needs.is_file()):
            with log.open('a') as stream:
                stream.write(f'Probing and compiling Cobalt hooks ({cobalt_installed_tag or "existing"})\n')
            need_rebuild = True
        if need_rebuild:
            rebuild_gamelib(installation, interactive=not args.noninteractive, launch_after=True)
        shader_status = 'skipped'
        if not args.no_shaders:
            shader_status = prepare_shaders_step(
                installation.root,
                app_path=stored,
                interactive=not args.noninteractive,
                log_path=log,
            )
    if not args.noninteractive:
        if shader_status in ('cancelled', 'failed'):
            dialog('--msgbox', tr(
                'Instalación completa. La preparación anticipada de shaders se omitió o canceló (se compilarán al jugar). Añadí Engage-Recomp.sh a Steam como juego externo. ',
                'Installation complete. Offline shader preparation was skipped or cancelled (shaders will compile on demand). Add Engage-Recomp.sh to Steam as a non-Steam game. ') + str(installation.root))
        else:
            dialog('--msgbox', tr('Instalación completa. Añadí Engage-Recomp.sh a Steam como juego externo. ',
                'Installation complete. Add Engage-Recomp.sh to Steam as a non-Steam game. ') + str(installation.root))


def _atomic_copy(src: Path, dst: Path):
    tmp = dst.with_name(dst.name + '.tmp')
    with src.open('rb') as sf, tmp.open('wb') as df:
        shutil.copyfileobj(sf, df, 1024 * 1024)
        df.flush()
        os.fsync(df.fileno())
    tmp.chmod(0o755 if dst.suffix == '.so' else 0o644)
    os.replace(tmp, dst)


def _copy_gamelib_outputs(output: Path, extracted: Path):
    target = extracted / 'engagegame.so'
    if output.resolve() == target.resolve():
        return
    _atomic_copy(output, target)
    for suf in ('.so.id', '.so.cheats', '.so.hooks', '.so.inline_hooks'):
        src = output.with_suffix(suf)
        dst = extracted / ('engagegame' + suf)
        if src.is_file():
            _atomic_copy(src, dst)
        elif suf != '.so.id':
            dst.unlink(missing_ok=True)
    sync_dir(extracted)


def _copy_modlib_outputs(output: Path | None, extracted: Path):
    if output is None:
        for suf in ('.so', '.so.id', '.so.manifest'):
            (extracted / ('engagemods' + suf)).unlink(missing_ok=True)
        sync_dir(extracted)
        return
    target = extracted / 'engagemods.so'
    if output.resolve() == target.resolve():
        return
    _atomic_copy(output, target)
    for suf in ('.so.id', '.so.manifest'):
        src = output.with_suffix(suf)
        dst = extracted / ('engagemods' + suf)
        if src.is_file():
            _atomic_copy(src, dst)
        else:
            dst.unlink(missing_ok=True)
    sync_dir(extracted)


def _probe_cobalt_needs(installation: Installation, bundle: Path | None = None, timeout: float = 25.0) -> bool:
    """Run headless ENGAGE_COBALT_PROBE=1 to discover Cobalt + .nro plugin hooks/patches into cache/cobalt-needs.txt."""
    engage_bin = (bundle or BUNDLE) / 'engage-recomp'
    extracted = installation.root / 'extracted'
    if not engage_bin.is_file() or not (extracted / 'engagegame.so').is_file() or not (extracted / 'engagemods.so').is_file():
        return False
    env = _mesa_cache_env(installation.root)
    env.update(
        ENGAGE_COBALT='1',
        ENGAGE_COBALT_PROBE='1',
        LARECOMP_NO_AUDIO='1',
        LARECOMP_DATA_ROOT=str(installation.root),
        LARECOMP_GAME_LIB=str(extracted / 'engagegame.so'),
        LARECOMP_MODS_LIB=str(extracted / 'engagemods.so'),
        SDL_VIDEODRIVER='dummy',
    )
    print('Probing Cobalt & plugins for required hooks and patches...', flush=True)
    proc = subprocess.Popen(
        [str(engage_bin), str(extracted), '--play'],
        cwd=installation.root, env=env,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, start_new_session=True,
    )
    try:
        try:
            out, _ = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            stop_session(proc)
            print('[cobalt-probe] timed out; continuing with any recorded needs', flush=True)
            return (installation.root / 'cache/cobalt-needs.txt').is_file()
        if proc.returncode != 0:
            tail = '\n'.join(out.splitlines()[-15:]) if out else ''
            print(f'[cobalt-probe] exited with {proc.returncode}; continuing\n{tail}', flush=True)
        return (installation.root / 'cache/cobalt-needs.txt').is_file()
    finally:
        if proc.poll() is None:
            stop_session(proc)


def _run_rebuild_worker(installation: Installation):
    extracted = installation.root / 'extracted'
    if not (extracted / 'exefs/main').is_file():
        raise ValueError(tr('Faltan archivos extraídos en ', 'Missing extracted game files in ') + str(extracted))
    cache_build = installation.root / 'cache/gamelib-build'
    cheats_file = installation.root / 'cheats.txt'
    mods_dir = installation.root / 'mods'
    cobalt_needs = installation.root / 'cache/cobalt-needs.txt'

    # 1) Compile engagemods.so if Cobalt or active .nro plugins are present (remove stale one if disabled).
    modlib_out = build_modlib(BUNDLE, cache_build, mods_dir) if mods_dir.is_dir() else None
    _copy_modlib_outputs(modlib_out, extracted)

    # 2) If Cobalt is active, probe its runtime hooks/inline hooks/patches so one rebuild covers everything.
    if modlib_out is not None and has_cobalt_mod(mods_dir):
        if 0x40bc00 not in compiled_hooks(extracted / 'engagegame.so'):
            # Bootstrap il2cpp_init hook (single chunk) so Cobalt runs during headless probe.
            boot_out = build(
                BUNDLE,
                cache_build,
                extracted / 'exefs',
                cheats_path=cheats_file if cheats_file.is_file() else None,
                mods_path=mods_dir,
                cobalt_needs=cobalt_needs if cobalt_needs.is_file() else None,
                incremental=True,
                existing_so=extracted / 'engagegame.so',
            )
            _copy_gamelib_outputs(boot_out, extracted)
        _probe_cobalt_needs(installation, BUNDLE)

    # 3) Incremental rebuild of engagegame.so with cheats, code mods, and probed Cobalt/plugin hooks & patches.
    output = build(
        BUNDLE,
        cache_build,
        extracted / 'exefs',
        cheats_path=cheats_file if cheats_file.is_file() else None,
        mods_path=mods_dir,
        cobalt_needs=cobalt_needs if cobalt_needs.is_file() else None,
        incremental=True,
        existing_so=extracted / 'engagegame.so',
    )
    _copy_gamelib_outputs(output, extracted)
    save_incremental_cache(cache_build, cache_build)


def rebuild_gamelib(installation: Installation, interactive: bool = True, *, launch_after: bool = False):
    """Rebuild the local game library, optionally as part of starting the game."""
    log = installation.root / 'rebuild.log'
    command = [sys.executable, str(Path(__file__).resolve()), '--rebuild-worker', '--root', str(installation.root)]
    with log.open('w', encoding='utf-8') as stream:
        process = subprocess.Popen(command, stdout=stream, stderr=subprocess.STDOUT, start_new_session=True)
        progress = None
        qdbus = shutil.which('qdbus6') or shutil.which('qdbus')
        if interactive:
            message = (tr('Actualizando el código del juego para esta versión. ',
                          'Updating the game code for this version. ') if launch_after else
                       tr('Recompilando el código del juego con mods y cheats. ',
                          'Rebuilding game code with mods and cheats. '))
            message += tr('Registro en ', 'Log at ') + str(log)
            progress = dialog('--progressbar', textwrap.fill(message, 72), '0').stdout.strip()
            if progress and qdbus:
                subprocess.run([qdbus, *shlex.split(progress), 'showCancelButton', 'true'], capture_output=True)
        try:
            while process.poll() is None:
                if progress and qdbus:
                    cancelled = subprocess.run([qdbus, *shlex.split(progress), 'wasCancelled'], capture_output=True, text=True)
                    if cancelled.returncode or cancelled.stdout.strip() == 'true':
                        raise KeyboardInterrupt
                    with log.open('rb') as tail:
                        tail.seek(max(0, log.stat().st_size - 1024))
                        lines = tail.read().decode(errors='replace').splitlines()
                    label = lines[-1][:240] if lines else tr('Preparando la compilación…', 'Preparing the build…')
                    subprocess.run([qdbus, *shlex.split(progress), 'setLabelText',
                        textwrap.fill(label, 72) + '\n' + textwrap.fill(str(log), 72)], capture_output=True)
                time.sleep(0.5)
            if process.returncode:
                raise RuntimeError('Rebuild failed. See ' + str(log))
        finally:
            if process.poll() is None:
                stop_session(process)
            if progress and qdbus:
                subprocess.run([qdbus, *shlex.split(progress), 'close'], capture_output=True)
    if interactive and not launch_after:
        dialog('--msgbox', tr(
            'Compilación finalizada. Se aplicaron los mods y cheats. Ya podés volver a abrir Engage Recomp.',
            'Compilation finished. Mods and cheats were applied. You can launch Engage Recomp again now.'
        ))


def main():
    parser = argparse.ArgumentParser()
    for flag in ('install', 'play', 'settings', 'prepare-shaders', 'no-shaders', 'force', 'noninteractive', 'no-dlc', 'cobalt', 'no-cobalt', 'rebuild', 'rebuild-worker'):
        parser.add_argument('--' + flag, action='store_true')
    for flag in ('root', 'exefs', 'romfs', 'dlc', 'worker', 'appimage', 'reuse-gamelib', 'cheats', 'mods'):
        parser.add_argument('--' + flag, type=Path)
    args = parser.parse_args()
    if args.dlc and args.no_dlc: parser.error('--dlc and --no-dlc are mutually exclusive')
    if args.cobalt and args.no_cobalt: parser.error('--cobalt and --no-cobalt are mutually exclusive')
    if args.worker:
        staged = args.worker / 'data/extracted'
        print('Copying ExeFS', flush=True)
        _copy_tree_parallel(args.exefs, staged / 'exefs')
        print('Copying RomFS', flush=True)
        _copy_tree_parallel(args.romfs, staged / 'romfs')
        if args.dlc:
            print('Copying DLC', flush=True)
            copy_dlc(validate_dlc(args.dlc), staged / 'dlc')
        reuse = getattr(args, 'reuse_gamelib', None)
        mods_arg = getattr(args, 'mods', None)
        if reuse and reusable_gamelib(reuse):
            print('Reusing verified game library', flush=True)
            shutil.copy2(reuse, staged / 'engagegame.so')
            (staged / 'engagegame.so.id').write_text(GAMELIB_ID + '\n')
            for suf in ('.so.cheats', '.so.hooks', '.so.inline_hooks'):
                if reuse.with_suffix(suf).is_file():
                    shutil.copy2(reuse.with_suffix(suf), staged / ('engagegame' + suf))
            existing_mods = reuse.parent / 'engagemods.so'
            if reusable_gamelib(existing_mods):
                shutil.copy2(existing_mods, staged / 'engagemods.so')
                for suf in ('.so.id', '.so.manifest'):
                    if existing_mods.with_suffix(suf).is_file():
                        shutil.copy2(existing_mods.with_suffix(suf), staged / ('engagemods' + suf))
        else:
            print('Generating and compiling game library', flush=True)
            cheats_path = getattr(args, 'cheats', None)
            output = build(BUNDLE, args.worker / 'compile', staged / 'exefs', cheats_path=cheats_path,
                           mods_path=mods_arg)
            shutil.copy2(output, staged / output.name)
            shutil.copy2(output.with_suffix('.so.id'), staged / 'engagegame.so.id')
            for suf in ('.so.cheats', '.so.hooks', '.so.inline_hooks'):
                if output.with_suffix(suf).is_file():
                    shutil.copy2(output.with_suffix(suf), staged / ('engagegame' + suf))
            if mods_arg and mods_arg.is_dir():
                modlib_out = build_modlib(BUNDLE, args.worker / 'compile', mods_arg)
                if modlib_out is not None:
                    shutil.copy2(modlib_out, staged / 'engagemods.so')
                    for suf in ('.so.id', '.so.manifest'):
                        if modlib_out.with_suffix(suf).is_file():
                            shutil.copy2(modlib_out.with_suffix(suf), staged / ('engagemods' + suf))
        return
    if args.rebuild_worker:
        _run_rebuild_worker(Installation(args.root or Path.home() / 'Games/Engage-Recomp'))
        return
    if args.prepare_shaders: return prepare_shaders_cli(args)
    if args.rebuild:
        installation = Installation(args.root or Path.home() / 'Games/Engage-Recomp')
        with installation.lock():
            installation.recover()
            rebuild_gamelib(installation, interactive=not args.noninteractive)
        return
    if args.install or not (args.play or args.settings): return install(args)
    installation = Installation(args.root or Path.home() / 'Games/Engage-Recomp')
    with installation.lock() as lock_fd:
        installation.recover()
        if args.settings:
            dialog('--msgbox', tr('Los FPS se eligen dentro del juego: F1 → Video → Frame rate.',
                'Choose FPS in game: F1 → Video → Frame rate.'))
            return
        extracted = installation.root / 'extracted'
        library = extracted / 'engagegame.so'
        if not library.is_file():
            raise ValueError(tr('Primero ejecutá el instalador para esta carpeta.', 'Run the installer for this folder first.'))
        if not reusable_gamelib(library, allow_symlink=True):
            rebuild_gamelib(installation, interactive=not args.noninteractive, launch_after=True)
            if not reusable_gamelib(library, allow_symlink=True):
                raise RuntimeError(tr('La compilación no produjo una biblioteca compatible. Consultá rebuild.log.',
                                      'The build did not produce a compatible library. See rebuild.log.'))
        rebuild_marker = installation.root / '.rebuild-requested'
        rebuild_marker.unlink(missing_ok=True)
        env = _mesa_cache_env(installation.root)
        env.update(LARECOMP_DATA_ROOT=str(installation.root),
            LARECOMP_GAME_LIB=str(extracted / 'engagegame.so'),
            LARECOMP_PACE='0', SDL_APP_ID='engage-recomp')
        if (extracted / 'engagemods.so').is_file():
            env.setdefault('LARECOMP_MODS_LIB', str(extracted / 'engagemods.so'))
        complete_frames = env.get('ENGAGE_COMPLETE_FRAMES') not in (None, '', '0')
        if complete_frames:
            (installation.root / 'cache/preparation.txt').unlink(missing_ok=True)
        process = subprocess.Popen([str(BUNDLE / 'engage-recomp'), str(extracted), '--play'],
            cwd=installation.root, env=env, pass_fds=(lock_fd,))
        progress = None
        status = 0
        term_sig = {'val': None}

        class _SignalExit(BaseException):
            pass

        def _stop_child(signum, _frame):
            first = term_sig['val'] is None
            term_sig['val'] = signum
            if process.poll() is None:
                try:
                    process.terminate()
                except OSError:
                    pass
            if first:
                raise _SignalExit()

        prev_sigs = {}
        for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            try:
                prev_sigs[sig] = signal.signal(sig, _stop_child)
            except (OSError, ValueError):
                pass
        try:
            if complete_frames:
                progress = subprocess.Popen(
                    [sys.executable, str(Path(__file__).with_name('preparation_window.py')),
                     str(installation.root), str(process.pid), str(BUNDLE / 'icon.png')],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                status = process.wait()
            except _SignalExit:
                pass
            if term_sig['val'] is not None and process.poll() is None:
                deadline = time.monotonic() + 5.0
                while process.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.05)
                if process.poll() is None:
                    try:
                        process.kill()
                    except OSError:
                        pass
                process.wait()
        finally:
            for sig, prev in prev_sigs.items():
                try:
                    signal.signal(sig, prev)
                except (OSError, ValueError):
                    pass
            if progress is not None:
                if progress.poll() is None: progress.terminate()
                progress.wait()
        if term_sig['val'] is not None:
            sys.exit(128 + term_sig['val'])
        if status == 42 or rebuild_marker.is_file():
            rebuild_marker.unlink(missing_ok=True)
            rebuild_gamelib(installation, interactive=not args.noninteractive)
            return
        if status:
            raise subprocess.CalledProcessError(status, 'engage-recomp')


if __name__ == '__main__':
    try: main()
    except KeyboardInterrupt: sys.exit(130)
    except Exception as error:
        traceback.print_exc()
        if '--noninteractive' not in sys.argv and '--worker' not in sys.argv and '--rebuild-worker' not in sys.argv: dialog('--error', str(error))
        sys.exit(1)
