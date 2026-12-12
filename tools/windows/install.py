"""Native Windows installation and launch for Engage Recomp."""
from argparse import ArgumentParser
import ctypes
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid

if not getattr(sys, 'frozen', False):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'linux'))
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'shader_prep'))

from app import _copy_tree_parallel, copy_dlc, download_and_install_cobalt, validate, validate_dlc
from engage_build import MOD_LIBRARY, build, build_modlib, has_cobalt_mod, missing_code_patches, reusable_gamelib
from install_core import Installation, atomic_json, digest
from engage_shader_extract import extract_seed


def command():
    if getattr(sys, 'frozen', False):
        return [sys.executable]
    return [sys.executable, str(Path(__file__).resolve())]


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


def prepare_shaders(root, bundle, files):
    with tempfile.TemporaryDirectory(prefix='shader-', dir=root / '.installer-work') as workspace:
        seed = Path(workspace) / 'seed.bin'
        extract_seed(exefs=files / 'exefs', romfs=files / 'romfs', out_seed=seed,
                     data_dir=bundle / 'shader-data')
        subprocess.run([str(bundle / 'engage-recomp.exe'), '--data-root', str(root),
                        '--prepare-shaders', str(seed)], cwd=root, check=True)


def create_desktop_shortcut(launcher):
    powershell = Path(os.environ['SystemRoot']) / 'System32/WindowsPowerShell/v1.0/powershell.exe'
    script = """
$ErrorActionPreference = 'Stop'
$desktop = [Environment]::GetFolderPath('DesktopDirectory')
$shell = New-Object -ComObject WScript.Shell
$link = $shell.CreateShortcut((Join-Path $desktop 'Engage Recomp.lnk'))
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
            if exefs is not None or imports:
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

            mods = root / 'mods'
            if cobalt and not has_cobalt_mod(mods) and not (mods / 'Cobalt').exists():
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
            else:
                library = build_libraries(root, bundle, files, stage / 'build')
            if getattr(sys, 'frozen', False):
                launcher = root / 'Play Engage.exe'
                staged_launcher = stage / 'Play Engage.exe'
                shutil.copyfile(bundle / 'Play Engage.exe', staged_launcher)
                staged_launcher.replace(launcher)
            activate(root, bundle, files, library)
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
                prepare_shaders(root, bundle, files)
            except Exception as error:
                print(f'[shaders] {error}; shaders will compile while playing.', file=sys.stderr)


def play(root):
    installation = Installation(root)
    root = installation.root
    with installation.lock():
        current = read_current(root)
        if current is None:
            raise ValueError('Engage Recomp is not installed in this folder.')
        bundle, files, library = (current[key] for key in ('bundle', 'files', 'library'))
        log = root / 'rebuild.log'
        needs = root / 'cache' / 'cobalt-needs.txt'
        mods = root / 'mods'
        mods_library = library.with_name(MOD_LIBRARY)
        if not needs.is_file() and mods_library.is_file() and has_cobalt_mod(mods):
            run_cobalt_probe(root, bundle, files, library, mods_library)
        with log.open('a', encoding='utf-8') as output:
            while True:
                if (not reusable_gamelib(library) or (root / '.rebuild-requested').exists()
                        or (library.parent / '.gamelib-build-in-progress').exists()
                        or missing_code_patches(library, files / 'exefs/main', root / 'cheats.txt',
                                                mods, needs)):
                    with redirect_output(output):
                        library = build_libraries(root, bundle, files, library.parent, incremental=True)
                    (root / '.rebuild-requested').unlink(missing_ok=True)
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
    status = tk.StringVar(value=tr('Deja ExeFS y RomFS vacíos para actualizar.', 'Leave ExeFS and RomFS empty to update.'))
    shaders = tk.BooleanVar(value=True)
    cobalt = tk.BooleanVar(value=False)
    ttk.Checkbutton(panel, variable=shaders, text=tr('Preparar shaders', 'Prepare shaders')).grid(
        row=4, column=0, columnspan=3, sticky='w')
    ttk.Checkbutton(panel, variable=cobalt, text=tr('Instalar Cobalt si falta', 'Install Cobalt if missing')).grid(
        row=5, column=0, columnspan=3, sticky='w')
    ttk.Label(panel, textvariable=status).grid(row=6, column=0, columnspan=3, sticky='w', pady=12)

    def poll():
        nonlocal worker
        code = worker.poll()
        if code is None:
            window.after(500, poll)
            return
        worker = None
        start.configure(state='normal')
        cancel.configure(state='disabled')
        status.set(tr('Instalación lista.', 'Installation ready.') if code == 0 else
                   tr('Instalación interrumpida. Consulta installation.log.',
                      'Installation interrupted. See installation.log.'))

    def begin():
        nonlocal worker
        root = Path(fields['root'].get()).expanduser().resolve()
        root.mkdir(parents=True, exist_ok=True)
        log = root / 'installation.log'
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
        status.set(tr('Instalando…', 'Installing…'))
        window.after(500, poll)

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
    start.grid(row=7, column=1, sticky='e')
    cancel = ttk.Button(panel, text=tr('Cancelar', 'Cancel'), state='disabled', command=stop)
    cancel.grid(row=7, column=2, padx=(8, 0))
    window.protocol('WM_DELETE_WINDOW', close)
    window.mainloop()


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--install', action='store_true')
    parser.add_argument('--play', action='store_true')
    parser.add_argument('--no-shaders', action='store_true')
    parser.add_argument('--cobalt', action='store_true')
    parser.add_argument('--prepare-shaders', action='store_true')
    parent = Path(sys.executable).parent if getattr(sys, 'frozen', False) else Path.cwd()
    parser.add_argument('--root', type=Path, default=parent)
    parser.add_argument('--payload', type=Path, default=parent / 'runtime')
    for name in ('exefs', 'romfs', 'dlc'):
        parser.add_argument('--' + name, type=Path)
    args = parser.parse_args()
    if args.install:
        install(args.root, args.payload, args.exefs, args.romfs, args.dlc,
                shaders=not args.no_shaders, cobalt=args.cobalt)
    elif args.prepare_shaders:
        installation = Installation(args.root)
        with installation.lock():
            current = read_current(installation.root)
            if current is None:
                raise ValueError('Engage Recomp is not installed in this folder.')
            prepare_shaders(installation.root, current['bundle'], current['files'])
    elif args.play or Path(sys.executable).stem.lower() == 'play engage':
        return play(args.root)
    else:
        interface(args)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
