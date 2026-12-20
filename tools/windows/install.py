"""Native Windows installation and launch for Engage Recomp."""
from argparse import ArgumentParser
import ctypes
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import uuid

if not getattr(sys, 'frozen', False):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'linux'))
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'shader_prep'))

from app import (_copy_tree_parallel, _find_existing_cobalt_dir, _query_translator_id,
                 copy_dlc, download_and_install_cobalt, fetch_cobalt_release_url,
                 installed_cobalt_tag, installed_dlc_ids, is_shader_prep_current,
                 merge_dlc_in_place, read_vk_pipeline_uuid, validate, validate_dlc)
from engage_build import (MOD_LIBRARY, _compiler_cmd, _windows_build_key, build,
                          build_modlib, has_cobalt_mod, missing_code_patches, reusable_gamelib)
from install_core import Installation, atomic_json, digest
from engage_shader_extract import extract_seed


def command():
    if getattr(sys, 'frozen', False):
        return [sys.executable]
    return [sys.executable, str(Path(__file__).resolve())]


def _is_spanish():
    try:
        return bool(ctypes.windll.kernel32.GetUserDefaultUILanguage() & 0x3ff == 10)
    except AttributeError:
        return os.environ.get('LANG', '').lower().startswith('es')


_COMPILE_UNIT_RE = re.compile(r'^Compiling\s+\[(\d+)/(\d+)\]')
_MODLIB_UNIT_RE = re.compile(r'^Compiling\s+modlib\s+\[(\d+)/(\d+)\]')


def _tail_last_line(path: Path) -> str:
    try:
        if not path.is_file():
            return ''
        size = path.stat().st_size
        with path.open('rb') as stream:
            if size > 4096:
                stream.seek(size - 4096)
            chunk = stream.read(4096).decode('utf-8', errors='replace')
        for raw in reversed(chunk.replace('\r', '\n').splitlines()):
            line = raw.strip()
            if line:
                return (line[:87] + '...') if len(line) > 90 else line
    except OSError:
        pass
    return ''


def _parse_install_progress(text: str, prev_pct: int = 0) -> int:
    pct = max(0, min(99, prev_pct))
    for raw in text.replace('\r', '\n').splitlines():
        line = raw.strip()
        if not line:
            continue
        if 'Copying runtime' in line or 'Copiando runtime' in line:
            pct = max(pct, 8)
        elif 'Copying game files' in line or 'Copiando datos' in line or 'Copying ExeFS' in line:
            pct = max(pct, 16)
        elif 'Copying RomFS' in line:
            pct = max(pct, 24)
        elif 'Copying DLC' in line:
            pct = max(pct, 32)
        elif 'Descargando Cobalt' in line or 'Cobalt' in line:
            pct = max(pct, 38)
        elif 'Generating game C sources' in line:
            pct = max(pct, 42)
        elif 'units' in line and 'Compiling ' in line:
            pct = max(pct, 45)
        elif m := _COMPILE_UNIT_RE.match(line):
            done_u, total_u = int(m.group(1)), max(1, int(m.group(2)))
            pct = max(pct, min(80, 45 + (35 * min(done_u, total_u)) // total_u))
        elif 'Linking engagegame' in line:
            pct = max(pct, 82)
        elif 'Built engagegame' in line:
            pct = max(pct, 85)
        elif m := _MODLIB_UNIT_RE.match(line):
            done_u, total_u = int(m.group(1)), max(1, int(m.group(2)))
            pct = max(pct, min(92, 86 + (6 * min(done_u, total_u)) // total_u))
        elif 'Built engagemods' in line:
            pct = max(pct, 93)
        elif 'Preparando shaders' in line or 'shader' in line.lower():
            pct = max(pct, 95)
    return pct


def _progress_ui_binary(bundle: Path | None = None) -> Path | None:
    candidates = []
    if bundle is not None:
        candidates.append(bundle / 'engage-progress.exe')
    if getattr(sys, 'frozen', False):
        candidates.append(Path(sys.executable).parent / 'engage-progress.exe')
    else:
        candidates.append(Path(__file__).resolve().parents[2] / 'build/windows-lgpl/engage-progress.exe')
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def _show_win32_error(text: str):
    try:
        ctypes.windll.user32.MessageBoxW(0, str(text), 'Engage Recomp', 0x10)
    except AttributeError:
        pass


def run_with_progress(log_path: Path, title_es: str, title_en: str, task, *,
                      mode: str = 'rebuild', bundle: Path | None = None):
    if os.environ.get('ENGAGE_REBUILD_NO_UI') == '1':
        return task()
    ui_exe = _progress_ui_binary(bundle)
    if ui_exe is None:
        return task()

    spanish = _is_spanish()
    offset = log_path.stat().st_size if log_path.is_file() else 0
    done_file = Path(tempfile.gettempdir()) / f'engage-progress-{os.getpid()}-{uuid.uuid4().hex}.done'
    done_file.unlink(missing_ok=True)
    cmd = [
        str(ui_exe),
        '--log', str(log_path),
        '--offset', str(offset),
        '--title', title_es if spanish else title_en,
        '--mode', mode,
        '--pid', str(os.getpid()),
        '--done-file', str(done_file),
    ]
    ui_proc = None
    try:
        ui_proc = subprocess.Popen(cmd)
    except OSError:
        ui_proc = None

    error = None
    try:
        return task()
    except BaseException as exc:
        error = exc
        raise
    finally:
        try:
            done_file.write_text('done', encoding='ascii')
        except OSError:
            pass
        if ui_proc is not None:
            try:
                ui_proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                ui_proc.terminate()
        done_file.unlink(missing_ok=True)
        if error is not None and getattr(sys, 'frozen', False):
            msg = (f'Falló la recompilación:\n{error}\n\nRevisa {log_path.name}.'
                   if spanish else
                   f'Rebuild failed:\n{error}\n\nSee {log_path.name}.')
            _show_win32_error(msg)


def read_current(root):
    path = root / 'current-windows.json'
    if not path.is_file():
        return None
    data = json.loads(path.read_text(encoding='utf-8'))
    for key, value in data.items():
        resolved = (root / value).resolve()
        if not resolved.is_relative_to(root):
            raise ValueError(f'Invalid installed path: {key}')
        data[key] = resolved
    return data


def activate(root, bundle, files, library):
    atomic_json(root / 'current-windows.json', {
        'bundle': str(bundle.relative_to(root)),
        'files': str(files.relative_to(root)),
        'library': str(library.relative_to(root)),
    })


def build_libraries(root, bundle, files, workspace, incremental=False, mods=None):
    mods = mods or root / 'mods'
    needs = root / 'cache' / 'cobalt-needs.txt'
    library = build(bundle, workspace, files / 'exefs', root / 'cheats.txt',
                    incremental=incremental, mods_path=mods, cobalt_needs=needs)
    mods_library = build_modlib(bundle, workspace, mods)
    if mods_library is not None and mods == root / 'mods' and has_cobalt_mod(mods):
        library = complete_cobalt_hooks(root, bundle, files, library, mods_library)
    return library


def complete_cobalt_hooks(root, bundle, files, library, mods_library):
    mods = root / 'mods'
    needs = root / 'cache' / 'cobalt-needs.txt'
    cheats = root / 'cheats.txt'
    run_cobalt_probe(root, bundle, files, library, mods_library)
    if needs.is_file() and missing_code_patches(library, files / 'exefs/main', cheats, mods, needs):
        return build(bundle, library.parent, files / 'exefs', cheats, incremental=True,
                     mods_path=mods, cobalt_needs=needs)
    return library


def run_cobalt_probe(root, bundle, files, library, mods_library):
    env = dict(os.environ, ENGAGE_COBALT='1', ENGAGE_COBALT_PROBE='window', LARECOMP_NO_AUDIO='1',
               LARECOMP_GAME_LIB=str(library), LARECOMP_MODS_LIB=str(mods_library), SDL_VIDEODRIVER='windows')
    with (root / 'cobalt-probe.log').open('ab') as log:
        try:
            subprocess.run([str(bundle / 'engage-recomp.exe'), '--data-root', str(root), '--play', str(files)],
                           cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=120, check=False)
        except subprocess.TimeoutExpired:
            print('[Cobalt] Hook discovery timed out. Keeping any recorded hooks.', flush=True)


def prepare_shaders(root, bundle, files, *, force=False):
    engage_exe = bundle / 'engage-recomp.exe'
    bin_sha = digest(engage_exe) if engage_exe.is_file() else ''
    translator_id = _query_translator_id(engage_exe)
    if not force and is_shader_prep_current(root, '', bin_sha, translator_id):
        print('[shaders] existing shader cache is up to date; skipping', flush=True)
        return False
    with tempfile.TemporaryDirectory(prefix='shader-', dir=root / '.installer-work') as workspace:
        seed = Path(workspace) / 'seed.bin'
        extract_seed(exefs=files / 'exefs', romfs=files / 'romfs', out_seed=seed,
                     data_dir=bundle / 'shader-data')
        subprocess.run([str(engage_exe), '--data-root', str(root),
                        '--prepare-shaders', str(seed)], cwd=root, check=True)
    cache = root / 'cache'
    cache.mkdir(parents=True, exist_ok=True)
    vk_uuid = read_vk_pipeline_uuid(cache)
    atomic_json(cache / 'prepare-meta.json', {
        'format': 1,
        'status': 'complete',
        'app_sha256': '',
        'bin_sha256': bin_sha,
        'translator_id': translator_id,
        'vk_pipeline_uuid': vk_uuid,
    })
    return True


def _prune_old_runtimes(root: Path, active_paths):
    """Remove superseded runtime/<uuid> directories not referenced by current-windows.json."""
    rt_root = root / 'runtime'
    if not rt_root.is_dir() or rt_root.is_symlink():
        return []
    keep = set()
    for p in active_paths:
        try:
            rel = Path(p).resolve().relative_to(rt_root.resolve())
            if rel.parts:
                keep.add(rel.parts[0])
        except ValueError:
            pass
    removed = []
    for entry in rt_root.iterdir():
        if entry.is_symlink() or not entry.is_dir() or entry.name in keep:
            continue
        if re.fullmatch(r'[0-9a-f]{32}', entry.name):
            shutil.rmtree(entry, ignore_errors=True)
            removed.append(entry.name)
    return removed


def _cobalt_needs_install_or_update(mods: Path) -> bool:
    cobalt_dir = _find_existing_cobalt_dir(mods)
    if cobalt_dir is None:
        return True
    if os.environ.get('ENGAGE_COBALT_ONLINE') == '0':
        return False
    cur_tag = installed_cobalt_tag(cobalt_dir)
    if not cur_tag:
        return False
    try:
        latest_tag, _ = fetch_cobalt_release_url()
    except Exception:
        return False
    return bool(latest_tag) and latest_tag != cur_tag


def _prepare_decoupled_build_meta(bundle: Path, build_dir: Path):
    meta_path = build_dir / 'build-meta.json'
    if not meta_path.is_file():
        return False
    try:
        meta = json.loads(meta_path.read_text(encoding='utf-8'))
        compiler = _compiler_cmd(bundle, build_dir / 'source/runtime')
        new_key = _windows_build_key(compiler, bundle / 'gamelib-src')
        if meta.get('build_key') != new_key:
            meta['build_key'] = new_key
            meta.pop('link_key', None)
            atomic_json(meta_path, meta)
        return True
    except (OSError, ValueError, KeyError):
        return False


def create_desktop_shortcut(launcher):
    powershell = Path(os.environ['SystemRoot']) / 'System32/WindowsPowerShell/v1.0/powershell.exe'
    script = """
$ErrorActionPreference = 'Stop'
$desktop = [Environment]::GetFolderPath('DesktopDirectory')
$shell = New-Object -ComObject WScript.Shell
$link = $shell.CreateShortcut((Join-Path $desktop 'Fire Emblem Engage Recomp.lnk'))
$link.TargetPath = $env:ENGAGE_SHORTCUT_TARGET
$link.WorkingDirectory = Split-Path -Parent $link.TargetPath
$link.IconLocation = $link.TargetPath + ',0'
$link.Save()
"""
    subprocess.run([str(powershell), '-NoProfile', '-NonInteractive', '-Command', script],
                   env=dict(os.environ, ENGAGE_SHORTCUT_TARGET=str(launcher)),
                   creationflags=subprocess.CREATE_NO_WINDOW, check=True)


def install(root, payload, exefs, romfs, dlc, shaders=True, cobalt=False):
    installation = Installation(root)
    root = installation.root
    if payload.resolve().is_relative_to(root):
        raise ValueError('Extract the installer ZIP outside the installation folder.')
    with installation.lock():
        current = read_current(root)
        if (exefs is None) != (romfs is None) or (not current and exefs is None):
            raise ValueError('Select both ExeFS and RomFS for a fresh installation.')
        if exefs is not None:
            for source in (exefs, romfs):
                if source.resolve().is_relative_to(root):
                    raise ValueError('Select game files outside the installation folder.')
            validate(exefs, romfs)
        imports = validate_dlc(dlc) if dlc is not None else []
        if not (payload / 'engage-recomp.exe').is_file():
            raise ValueError('Missing runtime payload. Extract the complete installer ZIP.')

        stage = root / 'runtime' / uuid.uuid4().hex
        stage.mkdir()
        added_cobalt = None
        try:
            bundle = stage / 'app'
            print('Copiando runtime / Copying runtime', flush=True)
            shutil.copytree(payload, bundle)
            files = current['files'] if current else None
            inplace = bool(current and exefs is None and os.environ.get('ENGAGE_WIN_INPLACE_UPDATE', '1') != '0')
            if inplace and imports:
                print('Fusionando DLC / Merging DLC in place', flush=True)
                merge_dlc_in_place(imports, files)
            elif exefs is not None or imports:
                files = stage / 'extracted'
                old = current['files'] if current else None
                print('Copiando datos / Copying game files', flush=True)
                _copy_tree_parallel(exefs or old / 'exefs', files / 'exefs')
                _copy_tree_parallel(romfs or old / 'romfs', files / 'romfs')
                if old and (old / 'dlc').is_dir():
                    imported_ids = {title for title, _ in imports}
                    for entry in (old / 'dlc').iterdir():
                        if entry.is_dir() and entry.name.upper() not in imported_ids:
                            _copy_tree_parallel(entry, files / 'dlc' / entry.name)
                copy_dlc(imports, files / 'dlc')
            elif current:
                print(f'DLC instalados / Installed DLCs: {sorted(installed_dlc_ids(files))}', flush=True)

            mods = root / 'mods'
            want_cobalt = cobalt and _cobalt_needs_install_or_update(mods)
            if want_cobalt and not has_cobalt_mod(mods) and not (mods / 'Cobalt').exists():
                print('Descargando Cobalt / Downloading Cobalt', flush=True)
                staged_mods = stage / 'mods'
                if mods.is_dir():
                    _copy_tree_parallel(mods, staged_mods)
                _, cobalt_dir = download_and_install_cobalt(staged_mods)
                library = build_libraries(root, bundle, files, stage / 'build', mods=staged_mods)
                mods.mkdir(exist_ok=True)
                installed_cobalt = mods / 'Cobalt'
                cobalt_dir.rename(installed_cobalt)
                added_cobalt = installed_cobalt
                mods_library = library.with_name(MOD_LIBRARY)
                if not mods_library.is_file():
                    raise RuntimeError('Cobalt was installed but engagemods.dll was not built.')
                library = complete_cobalt_hooks(root, bundle, files, library, mods_library)
            elif (current and exefs is None and reusable_gamelib(current['library'])
                    and not (current['library'].parent / '.gamelib-build-in-progress').exists()
                    and digest(current['bundle'] / 'engage-recomp.dll.a') == digest(bundle / 'engage-recomp.dll.a')
                    and not missing_code_patches(current['library'], files / 'exefs/main', root / 'cheats.txt',
                                                 root / 'mods', root / 'cache/cobalt-needs.txt')):
                library = current['library']
            elif (inplace and reusable_gamelib(current['library'])
                    and not (current['library'].parent / '.gamelib-build-in-progress').exists()
                    and _prepare_decoupled_build_meta(bundle, current['library'].parent)):
                print('Actualizando biblioteca incrementalmente / Incremental relink', flush=True)
                library = build_libraries(root, bundle, files, current['library'].parent, incremental=True)
            else:
                library = build_libraries(root, bundle, files, stage / 'build')
            if getattr(sys, 'frozen', False):
                launcher = root / 'Play Engage.exe'
                staged_launcher = stage / 'Play Engage.exe'
                shutil.copyfile(bundle / 'Play Engage.exe', staged_launcher)
                staged_launcher.replace(launcher)
            activate(root, bundle, files, library)
            _prune_old_runtimes(root, (bundle, files, library))
        except BaseException:
            if added_cobalt is not None:
                shutil.rmtree(added_cobalt, ignore_errors=True)
            shutil.rmtree(stage, ignore_errors=True)
            raise
        if getattr(sys, 'frozen', False):
            try:
                create_desktop_shortcut(launcher)
            except (OSError, subprocess.CalledProcessError) as error:
                print(f'[shortcut] {error}; launch {launcher} directly.', file=sys.stderr)
        if shaders:
            try:
                print('Preparando shaders / Preparing shaders', flush=True)
                prepare_shaders(root, bundle, files)
            except Exception as error:
                print(f'[shaders] {error}; shaders will compile while playing.', file=sys.stderr)


def play(root, bundle=None, files=None, library=None):
    installation = Installation(root)
    root = installation.root
    with installation.lock():
        if bundle is not None and files is not None and library is not None:
            bundle = Path(bundle).resolve()
            files = Path(files).resolve()
            library = Path(library).resolve()
        else:
            current = read_current(root)
            if current is None:
                raise ValueError('Engage Recomp is not installed in this folder.')
            bundle, files, library = (current[key] for key in ('bundle', 'files', 'library'))
        log = root / 'rebuild.log'
        needs = root / 'cache' / 'cobalt-needs.txt'
        mods = root / 'mods'
        mods_library = library.with_name(MOD_LIBRARY)
        if not needs.is_file() and mods_library.is_file() and has_cobalt_mod(mods):
            run_with_progress(
                root / 'cobalt-probe.log',
                'Detectando hooks de Cobalt…',
                'Discovering Cobalt hooks…',
                lambda: run_cobalt_probe(root, bundle, files, library, mods_library),
                mode='cobalt',
                bundle=bundle,
            )
        while True:
            if (not reusable_gamelib(library) or (root / '.rebuild-requested').exists()
                    or (library.parent / '.gamelib-build-in-progress').exists()
                    or missing_code_patches(library, files / 'exefs/main', root / 'cheats.txt',
                                            mods, needs)):
                def _do_rebuild():
                    with log.open('a', encoding='utf-8', buffering=1) as output, redirect_output(output):
                        rebuilt = build_libraries(root, bundle, files, library.parent, incremental=True)
                    (root / '.rebuild-requested').unlink(missing_ok=True)
                    return rebuilt

                library = run_with_progress(
                    log,
                    'Recompilando bibliotecas y mods…',
                    'Rebuilding game and mod libraries…',
                    _do_rebuild,
                    mode='rebuild',
                    bundle=bundle,
                )
            env = dict(os.environ, LARECOMP_GAME_LIB=str(library))
            result = subprocess.run([str(bundle / 'engage-recomp.exe'), '--data-root', str(root),
                                     '--play', str(files)], cwd=root, env=env, check=False)
            if result.returncode != 42:
                return result.returncode


def redirect_output(stream):
    from contextlib import ExitStack, redirect_stderr, redirect_stdout
    stack = ExitStack()
    stack.enter_context(redirect_stdout(stream))
    stack.enter_context(redirect_stderr(stream))
    return stack


def interface(args):
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    spanish = ctypes.windll.kernel32.GetUserDefaultUILanguage() & 0x3ff == 10

    def tr(es, en):
        return es if spanish else en

    window = tk.Tk()
    window.title('Engage Recomp')
    if getattr(sys, 'frozen', False):
        try:
            window.iconbitmap(sys.executable)
        except Exception:
            pass
    panel = ttk.Frame(window, padding=16)
    panel.grid(sticky='nsew')
    panel.columnconfigure(1, weight=1)
    window.columnconfigure(0, weight=1)
    fields = {}
    for row, (key, label, default) in enumerate((
        ('root', tr('Instalación', 'Installation folder'), Path.home() / 'Games/Engage-Recomp'),
        ('exefs', 'ExeFS 2.0.0', ''),
        ('romfs', 'RomFS 2.0.0', ''),
        ('dlc', tr('DLC opcional', 'Optional DLC'), ''),
    )):
        field = fields[key] = tk.StringVar(value=str(default))

        def browse(value=field, title=label):
            chosen = filedialog.askdirectory(title=title, parent=window)
            if chosen:
                value.set(chosen)

        ttk.Label(panel, text=label).grid(row=row, column=0, sticky='w', padx=(0, 12), pady=4)
        ttk.Entry(panel, textvariable=field, width=48).grid(row=row, column=1, sticky='ew')
        ttk.Button(panel, text=tr('Buscar', 'Browse'), command=browse).grid(row=row, column=2, padx=(8, 0))

    worker = None
    active_log = None
    log_offset = 0
    progress_pct = 0
    status = tk.StringVar(value=tr('Deja ExeFS y RomFS vacíos para actualizar.', 'Leave ExeFS and RomFS empty to update.'))
    detail = tk.StringVar(value='')
    shaders = tk.BooleanVar(value=True)
    cobalt = tk.BooleanVar(value=True)
    ttk.Checkbutton(panel, variable=shaders, text=tr('Preparar shaders', 'Prepare shaders')).grid(
        row=4, column=0, columnspan=3, sticky='w')
    ttk.Checkbutton(panel, variable=cobalt, text=tr('Instalar Cobalt si falta', 'Install Cobalt if missing')).grid(
        row=5, column=0, columnspan=3, sticky='w')
    bar = tk.Canvas(panel, width=440, height=22, bg='#e2e8f0', highlightthickness=1, highlightbackground='#cbd5e1')
    bar.grid(row=6, column=0, columnspan=3, sticky='ew', pady=(10, 4))
    ttk.Label(panel, textvariable=status).grid(row=7, column=0, columnspan=3, sticky='w', pady=(4, 0))
    ttk.Label(panel, textvariable=detail).grid(row=8, column=0, columnspan=3, sticky='w', pady=(2, 8))

    def draw_bar(pct: int):
        w = int(bar.winfo_width())
        h = int(bar.winfo_height())
        if w < 10:
            w = 440
        if h < 10:
            h = 22
        bar.delete('all')
        fill_w = int((w - 2) * max(0, min(100, pct)) / 100)
        if fill_w > 0:
            bar.create_rectangle(1, 1, 1 + fill_w, h - 1, fill='#16a34a', outline='')
        bar.create_text(w // 2, h // 2, text=f'{pct}%',
                        fill='#ffffff' if pct >= 52 else '#0f172a',
                        font=('Segoe UI', 9, 'bold'))

    draw_bar(0)

    def poll():
        nonlocal worker, log_offset, progress_pct
        if active_log is not None:
            line = _tail_last_line(active_log)
            if line:
                detail.set(line)
            try:
                if active_log.is_file():
                    with active_log.open('rb') as stream:
                        stream.seek(log_offset)
                        chunk = stream.read().decode('utf-8', errors='replace')
                        log_offset = stream.tell()
                    if chunk:
                        progress_pct = _parse_install_progress(chunk, progress_pct)
                        draw_bar(progress_pct)
            except OSError:
                pass
        code = worker.poll()
        if code is None:
            window.after(250, poll)
            return
        worker = None
        if code == 0:
            progress_pct = 100
            draw_bar(100)
        start.configure(state='normal')
        cancel.configure(state='disabled')
        status.set(tr('Instalación lista.', 'Installation ready.') if code == 0 else
                   tr('Instalación interrumpida. Consulta installation.log.',
                      'Installation interrupted. See installation.log.'))

    def begin():
        nonlocal worker, active_log, log_offset, progress_pct
        root = Path(fields['root'].get()).expanduser().resolve()
        root.mkdir(parents=True, exist_ok=True)
        log = root / 'installation.log'
        active_log = log
        log_offset = log.stat().st_size if log.is_file() else 0
        progress_pct = 2
        draw_bar(progress_pct)
        argv = command() + ['--install', '--root', str(root), '--payload', str(args.payload)]
        if not shaders.get():
            argv.append('--no-shaders')
        if cobalt.get():
            argv.append('--cobalt')
        for name, field in fields.items():
            if name != 'root' and field.get():
                argv += ['--' + name, field.get()]
        env = dict(os.environ, PYTHONUNBUFFERED='1')
        with log.open('ab') as output:
            worker = subprocess.Popen(argv, stdout=output, stderr=subprocess.STDOUT, env=env,
                                      creationflags=subprocess.CREATE_NO_WINDOW)
        start.configure(state='disabled')
        cancel.configure(state='normal')
        detail.set('')
        status.set(tr('Instalando…', 'Installing…'))
        window.after(250, poll)

    def stop():
        if worker and worker.poll() is None:
            subprocess.run(['taskkill.exe', '/PID', str(worker.pid), '/T', '/F'], check=False,
                           creationflags=subprocess.CREATE_NO_WINDOW, stdout=subprocess.DEVNULL)

    def close():
        if worker and worker.poll() is None:
            if not messagebox.askyesno(window.title(), tr('¿Cancelar instalación?', 'Cancel installation?')):
                return
            stop()
        window.destroy()

    start = ttk.Button(panel, text=tr('Instalar o actualizar', 'Install or update'), command=begin)
    start.grid(row=9, column=1, sticky='e')
    cancel = ttk.Button(panel, text=tr('Cancelar', 'Cancel'), state='disabled', command=stop)
    cancel.grid(row=9, column=2, padx=(8, 0))
    window.protocol('WM_DELETE_WINDOW', close)
    window.mainloop()


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--install', action='store_true')
    parser.add_argument('--play', action='store_true')
    parser.add_argument('--no-shaders', action='store_true')
    parser.add_argument('--cobalt', action='store_true')
    parser.add_argument('--prepare-shaders', action='store_true')
    parser.add_argument('--install-cobalt', action='store_true')
    parent = Path(sys.executable).parent if getattr(sys, 'frozen', False) else Path.cwd()
    parser.add_argument('--root', type=Path, default=parent)
    parser.add_argument('--payload', type=Path, default=parent / 'runtime')
    parser.add_argument('--bundle', type=Path)
    parser.add_argument('--files', type=Path)
    parser.add_argument('--library', type=Path)
    for name in ('exefs', 'romfs', 'dlc'):
        parser.add_argument('--' + name, type=Path)
    args = parser.parse_args()
    if args.install_cobalt:
        root = Path(args.root).expanduser().resolve()
        cache = root / 'cache'
        cache.mkdir(parents=True, exist_ok=True)
        status_file = cache / '.cobalt-install-status'
        if os.environ.get('ENGAGE_COBALT_ONLINE') == '0':
            status_file.write_text('Cobalt online download disabled (ENGAGE_COBALT_ONLINE=0).', encoding='utf-8')
            return 0
        try:
            status_file.write_text('Checking latest Cobalt release...', encoding='utf-8')
            tag, _ = download_and_install_cobalt(root / 'mods')
            (cache / 'cobalt-needs.txt').unlink(missing_ok=True)
            status_file.write_text(f'Installed Cobalt {tag}. Use Close and Rebuild to apply.', encoding='utf-8')
        except Exception as err:
            status_file.write_text(f'ERROR: Cobalt install failed: {err}', encoding='utf-8')
            return 1
        return 0
    if args.install:
        install(args.root, args.payload, args.exefs, args.romfs, args.dlc,
                shaders=not args.no_shaders, cobalt=args.cobalt)
    elif args.prepare_shaders:
        installation = Installation(args.root)
        with installation.lock():
            current = read_current(installation.root)
            if current is None:
                raise ValueError('Engage Recomp is not installed in this folder.')
            prepare_shaders(installation.root, current['bundle'], current['files'], force=True)
    elif args.play or Path(sys.executable).stem.lower() == 'play engage':
        return play(args.root, bundle=args.bundle, files=args.files, library=args.library)
    else:
        interface(args)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
