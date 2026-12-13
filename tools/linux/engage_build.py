"""Build Engage's game and mods libraries using the bundled generator and Zig."""
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
from pathlib import Path
import os
import shutil
import subprocess
import struct
import re
import sys
import threading
import time

WINDOWS = os.name == 'nt'
LIB_SUFFIX = '.dll' if WINDOWS else '.so'
GAME_LIBRARY = 'engagegame' + LIB_SUFFIX
MOD_LIBRARY = 'engagemods' + LIB_SUFFIX


def _run_build_command(command, *, env):
    options = {}
    if WINDOWS:
        options['creationflags'] = subprocess.CREATE_NO_WINDOW
        try:
            sys.stdout.fileno()
        except (AttributeError, OSError, ValueError):
            pass
        else:
            options.update(stdout=sys.stdout, stderr=subprocess.STDOUT)
    subprocess.run(command, env=env, check=True, **options)


def _gamelib_id():
    if not WINDOWS:
        return 'engage-035-perf-v8'
    driver = Path(__file__).resolve()
    bundled = driver.parent / 'gamelib-src/gamelib.h'
    if getattr(sys, 'frozen', False):
        header = Path(sys._MEIPASS) / 'gamelib.h'
    else:
        header = bundled if bundled.is_file() else driver.parents[2] / 'runtime/gamelib.h'
    return re.search(r'^#define GAMELIB_ID "(engage-[^"]+)"$', header.read_text(encoding='utf-8'), re.M)[1]


GAMELIB_ID = _gamelib_id()


def _sidecar(library: Path, suffix: str) -> Path:
    return library.with_name(library.name + '.' + suffix)

# cheats.py / modpatch.py: beside this file in the AppImage, in tools/ in a source checkout
for _dir in (Path(__file__).resolve().parent, Path(__file__).resolve().parents[1]):
    if (_dir / 'modpatch.py').is_file() and str(_dir) not in sys.path:
        sys.path.append(str(_dir))


def reusable_gamelib(path: Path, *, allow_symlink: bool = False) -> bool:
    if (not allow_symlink and path.is_symlink()) or not path.is_file():
        return False
    try:
        return _sidecar(path, 'id').read_text(encoding='ascii').strip() == GAMELIB_ID
    except (OSError, UnicodeError):
        return False


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def _copy_if_different(src: Path, dst: Path):
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_file() and src.is_file() and dst.stat().st_size == src.stat().st_size:
        if dst.read_bytes() == src.read_bytes():
            return
    tmp = dst.with_name(dst.name + '.tmp')
    shutil.copy2(src, tmp)
    tmp.replace(dst)


def save_incremental_cache(src_workspace: Path, cache_dir: Path):
    """Persist object files and main chunk metadata into cache/gamelib-build/ (without bulky untouched C)."""
    src_workspace = src_workspace.resolve()
    cache_dir = cache_dir.resolve()
    if src_workspace == cache_dir:
        # Already built inside cache_dir; prune bulky untouched C files in place.
        for mod in ('sdk', 'subsdk0'):
            mod_dir = cache_dir / 'generated' / mod
            if mod_dir.is_dir():
                for cfile in mod_dir.glob('*.c'):
                    cfile.unlink(missing_ok=True)
        main_dir = cache_dir / 'generated/main'
        if main_dir.is_dir() and (main_dir / 'main_chunks.json').is_file():
            for cfile in main_dir.glob('main_*.c'):
                if cfile.name != 'main_table.c':
                    cfile.unlink(missing_ok=True)
        (cache_dir / GAME_LIBRARY).unlink(missing_ok=True)
        return
    if cache_dir.exists():
        shutil.rmtree(cache_dir)
    cache_dir.mkdir(parents=True, exist_ok=True)
    for name in ('build-meta.json', 'compiler-probe.o'):
        p = src_workspace / name
        if p.is_file():
            shutil.copy2(p, cache_dir / name)
    if (src_workspace / 'source').is_dir():
        shutil.copytree(src_workspace / 'source', cache_dir / 'source')
    if (src_workspace / 'objects').is_dir():
        shutil.copytree(src_workspace / 'objects', cache_dir / 'objects')
    src_main = src_workspace / 'generated/main'
    dst_main = cache_dir / 'generated/main'
    if src_main.is_dir():
        dst_main.mkdir(parents=True, exist_ok=True)
        for keep in ('main_chunks.json', 'main_table.c', 'cheat_variants.txt', 'hook_points.txt', 'inline_hooks.txt'):
            if (src_main / keep).is_file():
                shutil.copy2(src_main / keep, dst_main / keep)
    if (src_workspace / 'generated/modlib').is_dir():
        shutil.copytree(src_workspace / 'generated/modlib', cache_dir / 'generated/modlib')
    if (src_workspace / 'zig-cache').is_dir():
        shutil.copytree(src_workspace / 'zig-cache', cache_dir / 'zig-cache')
    for so_name in (GAME_LIBRARY + '.id', GAME_LIBRARY + '.cheats', GAME_LIBRARY + '.hooks',
                    GAME_LIBRARY + '.inline_hooks', MOD_LIBRARY + '.id', MOD_LIBRARY + '.manifest'):
        p = src_workspace / so_name
        if p.is_file():
            shutil.copy2(p, cache_dir / so_name)

def nso_layout(path: Path):
    """(build id hex, .text (offset, size), image size) of an NSO from its header (no decompression)."""
    raw = path.read_bytes()[:0x100]
    if raw[:4] != b'NSO0': raise ValueError(f'{path} is not an NSO')
    text = struct.unpack_from('<II', raw, 0x14)
    data_off, data_size = struct.unpack_from('<II', raw, 0x34)
    bss = struct.unpack_from('<I', raw, 0x3C)[0]
    return raw[0x40:0x60].rstrip(b'\0').hex(), text, data_off + data_size + bss


def compiled_variants(library: Path):
    """{(offset, word)} the library was built with (its .so.cheats: cheats' and code mods' instruction variants)."""
    out = set()
    try:
        for line in _sidecar(library, 'cheats').read_text(encoding='ascii').splitlines():
            parts = line.split()
            if len(parts) == 2:
                out.add((int(parts[0], 16), int(parts[1], 16)))
    except (OSError, ValueError):
        pass
    return out


def compiled_hooks(library: Path):
    """Set of main offsets covered by .so.hooks (both direct-compiled and verified indirect)."""
    out = set()
    try:
        for line in _sidecar(library, 'hooks').read_text(encoding='ascii').splitlines():
            tok = line.split('#', 1)[0].strip()
            if not tok:
                continue
            if tok.startswith('indirect '):
                tok = tok[9:].strip()
            out.add(int(tok, 16))
    except (OSError, ValueError):
        pass
    return out


def compiled_inline_hooks(library: Path):
    """Set of main instruction offsets compiled in .so.inline_hooks."""
    out = set()
    try:
        for line in _sidecar(library, 'inline_hooks').read_text(encoding='ascii').splitlines():
            tok = line.split('#', 1)[0].strip()
            if tok:
                out.add(int(tok, 16))
    except (OSError, ValueError):
        pass
    return out


def has_cobalt_mod(mods_dir: Path | None) -> bool:
    """Return True if mods_dir contains an active (non-dot) Cobalt subsdk9."""
    if not mods_dir or not mods_dir.is_dir():
        return False
    try:
        import modlib_gen
        return modlib_gen.find_cobalt_nso(mods_dir) is not None
    except Exception:
        return False


def compiled_modlib_ids(mods_lib: Path, *, allow_symlink: bool = False) -> set[str]:
    """Set of build_ids compiled into engagemods.so when it matches GAMELIB_ID."""
    if not reusable_gamelib(mods_lib, allow_symlink=allow_symlink):
        return set()
    try:
        data = json.loads(_sidecar(mods_lib, 'manifest').read_text(encoding='utf-8'))
        return {m['build_id'] for m in data.get('modules', []) if m.get('build_id')}
    except (OSError, ValueError, KeyError):
        return set()


def missing_code_patches(library: Path, main: Path, cheats_path: Path | None, mods_dir: Path | None,
                         cobalt_needs: Path | None = None):
    """The cheats, code mods, Cobalt/plugins, and hooks the libraries don't have compiled in ([] = none)."""
    import cheats
    import modpatch
    build_id, text, size = nso_layout(main)
    have = compiled_variants(library)
    lo, hi = text[0], text[0] + text[1]
    missing = []
    if cheats_path and cheats_path.is_file():
        for name, words in cheats.parse(str(cheats_path)):
            needed = cheats.code_variants_of(words, lambda off: lo <= off < hi and off % 4 == 0)
            if any((off, w) not in have for off, ws in needed.items() for w in ws):
                missing.append('cheat ' + name)
    if mods_dir and mods_dir.is_dir():
        mods = modpatch.scan_mods(str(mods_dir), build_id)
        final = modpatch.overlay(mods, range(size))
        by_word = {}
        for off, b in final.items():
            if lo <= off < hi:
                by_word.setdefault(off & ~3, {})[off & 3] = b
        for mod in mods:
            touched = {(off + i) & ~3 for off, d in mod.patches for i in range(len(d)) if lo <= off + i < hi}
            for w in touched:
                want = by_word[w]
                if not any(o == w and all(((word >> (8 * i)) & 0xFF) == b for i, b in want.items()) for o, word in have):
                    missing.append('mod ' + mod.name)
                    break
        # Check Cobalt (subsdk9) and active .nro plugins against engagemods.so
        try:
            import modlib_gen
            mods_lib = library.parent / MOD_LIBRARY
            have_ids = compiled_modlib_ids(mods_lib, allow_symlink=library.is_symlink())
            cobalt_nso = modlib_gen.find_cobalt_nso(mods_dir)
            if cobalt_nso is not None:
                cbid = modlib_gen._nso_build_id_bytes(cobalt_nso.read_bytes()[:0x60])
                if cbid and cbid not in have_ids:
                    missing.append('Cobalt')
                if modlib_gen.IL2CPP_INIT_OFFSET not in compiled_hooks(library):
                    missing.append('Cobalt il2cpp_init hook')
            # Discover active .nro build IDs (folders and .zip archives) without writing temp files
            import zipfile
            for entry in sorted(mods_dir.iterdir(), key=lambda p: p.name.lower()):
                if entry.name.startswith('.') or entry.name == '__MACOSX':
                    continue
                if entry.is_dir():
                    for cand in list(entry.glob('*.nro')) + list((entry / 'plugins').glob('*.nro') if (entry / 'plugins').is_dir() else []):
                        bid = modlib_gen._nro_build_id_bytes(cand.read_bytes()[:0x60])
                        if bid and bid not in have_ids:
                            missing.append('plugin ' + cand.name)
                elif entry.is_file() and entry.suffix.lower() == '.zip':
                    try:
                        with zipfile.ZipFile(entry, 'r') as zf:
                            for info in sorted(zf.infolist(), key=lambda i: i.filename.lower()):
                                if info.is_dir() or not info.filename.lower().endswith('.nro'):
                                    continue
                                if info.filename.startswith('__MACOSX/') or '/.' in info.filename:
                                    continue
                                with zf.open(info, 'r') as zstream:
                                    bid = modlib_gen._nro_build_id_bytes(zstream.read(0x60))
                                if bid and bid not in have_ids:
                                    missing.append('plugin ' + Path(info.filename).name)
                    except (OSError, zipfile.BadZipFile):
                        pass
        except Exception:
            pass
    if cobalt_needs and cobalt_needs.is_file():
        try:
            import modlib_gen
            req_hooks, req_inlines, req_patches = modlib_gen.parse_cobalt_needs(cobalt_needs)
            have_hooks = compiled_hooks(library)
            have_inlines = compiled_inline_hooks(library)
            if any(lo <= off < hi and off not in have_hooks for off in req_hooks):
                missing.append('Cobalt hooks')
            if any(lo <= off < hi and off not in have_inlines for off in req_inlines):
                missing.append('Cobalt inline hooks')
            if any(lo <= off < hi and (off, w) not in have for off, ws in req_patches.items() for w in ws):
                missing.append('Cobalt code patches')
        except Exception:
            pass
    return missing


def verify_library(path):
    """Reject accidentally incomplete guest linkage without external binutils."""
    if WINDOWS:
        with path.open('rb') as binary:
            dos = binary.read(64)
            if len(dos) == 64 and dos[:2] == b'MZ':
                binary.seek(struct.unpack_from('<I', dos, 60)[0])
                pe = binary.read(26)
                if (len(pe) == 26 and pe[:6] == b'PE\0\0\x64\x86'
                        and struct.unpack_from('<H', pe, 22)[0] & 0x2000
                        and pe[24:] == b'\x0b\x02'):
                    return
        raise ValueError('Expected an x86-64 PE32+ DLL')
    raw = path.read_bytes()
    if raw[:6] != b'\x7fELF\x02\x01': raise ValueError('Expected little-endian ELF64')
    shoff = struct.unpack_from('<Q', raw, 40)[0]
    entsize, count = struct.unpack_from('<HH', raw, 58)
    sections = [struct.unpack_from('<IIQQQQIIQQ', raw, shoff + i * entsize) for i in range(count)]
    missing = []
    for section in sections:
        if section[1] != 11: continue  # SHT_DYNSYM
        strings = sections[section[6]]
        table = raw[strings[4]:strings[4]+strings[5]]
        for offset in range(section[4], section[4] + section[5], section[9]):
            name, info, other, index, value, size = struct.unpack_from('<IBBHQQ', raw, offset)
            if index: continue
            symbol = table[name:table.find(b'\0', name)].decode('ascii', errors='replace')
            if re.fullmatch(r'f_[0-9a-f]+(?:_.*)?', symbol): missing.append(symbol)
    if missing: raise ValueError('Unresolved guest functions: ' + ', '.join(missing[:30]))


def _compiler_cmd(bundle: Path, source: Path) -> list[str]:
    zig = bundle / ('zig/zig.exe' if WINDOWS else 'zig/zig')
    return [
        os.environ.get('ENGAGE_ZIG', str(zig)), 'cc', '-target',
        'x86_64-windows-gnu' if WINDOWS else 'x86_64-linux-gnu',
        '-O1', '-g0', '-fno-strict-aliasing', '-Wno-return-type', '-Wno-unused-label',
        '-fvisibility=hidden', '-mcpu=x86_64_v3', *([] if WINDOWS else ['-fPIC']), '-momit-leaf-frame-pointer',
        # (the Cpu has more uses than the default 100 in most functions: without this __restrict does nothing there)
        '-mllvm', '-capture-tracking-max-uses-to-explore=2000', '-I' + str(source),
    ]


def _link_imports(bundle: Path) -> list[str]:
    return [str(bundle / 'engage-recomp.dll.a')] if WINDOWS else []


def _write_object_response(response: Path, objects: list[Path]) -> None:
    # Zig expects UTF-8 even on Windows systems with a legacy ANSI code page.
    arguments = ['"' + str(path).replace('\\', '\\\\').replace('"', '\\"') + '"' for path in objects]
    response.write_text('\n'.join(arguments), encoding='utf-8', newline='\n')


def _windows_build_key(compiler, headers):
    inputs = (Path(compiler[0]), *sorted(headers.glob('*.h')))
    fingerprint = hashlib.sha256('\n'.join([GAMELIB_ID, *compiler[1:-1]]).encode())
    for path in inputs:
        fingerprint.update(bytes.fromhex(_sha256_file(path)))
    return fingerprint.hexdigest()


def _windows_link_key(bundle):
    import_lib = Path(bundle) / 'engage-recomp.dll.a'
    return _sha256_file(import_lib) if import_lib.is_file() else None


def _pick_workers() -> int:
    cpus = os.cpu_count() or 4
    avail_mib = 8192
    try:
        with open('/proc/meminfo', 'r', encoding='ascii', errors='ignore') as mf:
            for line in mf:
                if line.startswith('MemAvailable:'):
                    avail_mib = max(2048, int(line.split()[1]) // 1024)
                    break
    except OSError:
        pass
    # Each zig cc worker uses ~200-350 MB RSS; allow all logical threads when RAM permits.
    return max(1, min(16, cpus, max(4, avail_mib // 450)))


def _engagegen_cmd(bundle: Path) -> list[str]:
    override = os.environ.get('ENGAGE_GEN_CMD')
    if override:
        return json.loads(override) if override.lstrip().startswith('[') else override.split()
    return [str(bundle / ('engagegen/engagegen.exe' if WINDOWS else 'engagegen/engagegen'))]


def build_modlib(bundle: Path, workspace: Path, mods_path: Path | None) -> Path | None:
    """Build engagemods.so (Cobalt subsdk9 + active .nro plugins) with the same uniform flags as engagegame.so.

    Returns the built engagemods.so path, or None if no Cobalt/plugin modules are enabled.
    """
    bundle, workspace = bundle.resolve(), workspace.resolve()
    workspace.mkdir(parents=True, exist_ok=True)
    source = workspace / 'source/runtime'
    source.mkdir(parents=True, exist_ok=True)
    headers = bundle / 'gamelib-src'
    for file in headers.iterdir():
        if file.is_file():
            _copy_if_different(file, source / file.name)
    environment = dict(
        os.environ,
        ZIG_GLOBAL_CACHE_DIR=str(workspace / 'zig-cache/global'),
        ZIG_LOCAL_CACHE_DIR=str(workspace / 'zig-cache/local'),
    )
    cmd = _engagegen_cmd(bundle) + ['--workspace', str(workspace), '--modlib-only']
    if mods_path and mods_path.is_dir():
        cmd += ['--mods', str(mods_path.resolve())]
    t_start = time.monotonic()
    _run_build_command(cmd, env=environment)
    manifest_path = workspace / 'generated/modlib/modlib_manifest.json'
    if not manifest_path.is_file():
        return None
    manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
    modules = manifest.get('modules', [])
    output = workspace / MOD_LIBRARY
    if not modules:
        for p in (output, _sidecar(output, 'id'), _sidecar(output, 'manifest')):
            p.unlink(missing_ok=True)
        return None

    compiler = _compiler_cmd(bundle, source)
    object_dir = workspace / 'objects/modlib'
    if WINDOWS:
        object_dir /= _windows_build_key(compiler, headers)[:16]
    objects: list[Path] = []
    jobs: list[tuple[Path, Path, list[str]]] = []
    mod_root = workspace / 'generated/modlib'
    for m in modules:
        c_name = m['c_name']
        c_dir = mod_root / c_name
        o_dir = object_dir / f"{c_name}_{m['build_id'][:16]}_{m['base']:x}"
        o_dir.mkdir(parents=True, exist_ok=True)
        for cfile in sorted(c_dir.glob('*.c')):
            ofile = o_dir / cfile.with_suffix('.o').name
            objects.append(ofile)
            if not (ofile.is_file() and ofile.stat().st_size > 0 and ofile.stat().st_mtime >= cfile.stat().st_mtime):
                jobs.append((cfile, ofile, []))

    entry_c = mod_root / 'modlib_entry.c'
    entry_o = object_dir / 'modlib_entry.o'
    entry_o.parent.mkdir(parents=True, exist_ok=True)
    objects.append(entry_o)
    jobs.append((entry_c, entry_o, [f'-DGAMELIB_ID="{GAMELIB_ID}"']))

    jobs.sort(key=lambda triple: triple[0].stat().st_size, reverse=True)
    workers = min(len(jobs), _pick_workers()) if jobs else 1
    if jobs:
        total = len(jobs)
        completed = 0
        progress_lock = threading.Lock()
        print(f'Compiling {total} modlib units (-O1) with {workers} workers', flush=True)
        def compile_one(triple):
            nonlocal completed
            cfile, ofile, extra = triple
            tmp = ofile.with_suffix('.o.tmp')
            _run_build_command(compiler + extra + ['-c', str(cfile), '-o', str(tmp)], env=environment)
            tmp.replace(ofile)
            with progress_lock:
                completed += 1
                print(f'Compiling modlib [{completed}/{total}] {cfile.name}', flush=True)
        with ThreadPoolExecutor(max_workers=workers) as pool:
            futures = [pool.submit(compile_one, triple) for triple in jobs]
            try:
                for future in as_completed(futures):
                    future.result()
            except BaseException:
                for future in futures:
                    future.cancel()
                raise

    print(f'Linking {output.name}...', flush=True)
    temporary = _sidecar(output, 'tmp')
    response = workspace / 'modlib_objects.rsp'
    _write_object_response(response, objects)
    _run_build_command(compiler + ['-shared', '@' + str(response)] + _link_imports(bundle) + ['-o', str(temporary)], env=environment)
    verify_library(temporary)
    temporary.replace(output)
    _sidecar(output, 'id').write_text(GAMELIB_ID + '\n')
    _copy_if_different(manifest_path, _sidecar(output, 'manifest'))
    t_end = time.monotonic()
    print(f'Built {output.name} ({len(modules)} module(s)) in {t_end - t_start:.1f}s', flush=True)
    return output


def main():
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', required=True, type=Path)
    parser.add_argument('--workspace', required=True, type=Path)
    parser.add_argument('--exefs', required=True, type=Path)
    parser.add_argument('--cheats', type=Path)
    parser.add_argument('--mods', type=Path)
    parser.add_argument('--cobalt-needs', type=Path)
    parser.add_argument('--incremental', action='store_true')
    args = parser.parse_args()
    build(args.bundle, args.workspace, args.exefs, args.cheats,
          incremental=args.incremental, mods_path=args.mods, cobalt_needs=args.cobalt_needs)
    if args.mods is not None:
        build_modlib(args.bundle, args.workspace, args.mods)


def build(bundle: Path, workspace: Path, exefs: Path, cheats_path: Path | None = None,
          incremental: bool = False, existing_so: Path | None = None, mods_path: Path | None = None,
          cobalt_needs: Path | None = None):
    bundle, workspace, exefs = bundle.resolve(), workspace.resolve(), exefs.resolve()
    workspace.mkdir(parents=True, exist_ok=True)
    source = workspace / 'source/runtime'
    source.mkdir(parents=True, exist_ok=True)
    headers = bundle / 'gamelib-src'
    for file in headers.iterdir():
        if file.is_file():
            _copy_if_different(file, source / file.name)
    resolved_cheats = str(cheats_path.resolve()) if (cheats_path and cheats_path.is_file()) else os.devnull
    environment = dict(os.environ, LARECOMP_CHEATS=resolved_cheats,
        ZIG_GLOBAL_CACHE_DIR=str(workspace / 'zig-cache/global'),
        ZIG_LOCAL_CACHE_DIR=str(workspace / 'zig-cache/local'))
    resume = os.environ.get('ENGAGE_GAMELIB_RESUME', '0').strip() not in ('', '0', 'false', 'no')
    compiler = _compiler_cmd(bundle, source)
    build_key = _windows_build_key(compiler, headers) if WINDOWS else None
    link_key = _windows_link_key(bundle) if WINDOWS else None
    if WINDOWS:
        resume = False
    t_start = time.monotonic()
    probe = workspace / 'compiler-probe.c'
    probe_obj = workspace / 'compiler-probe.o'
    if not (incremental and probe_obj.is_file()):
        probe.write_text('#include "cpu.h"\nint engage_compiler_probe(void) { return sizeof(Cpu)>0; }\n')
        _run_build_command(compiler + ['-c', str(probe), '-o', str(probe_obj)], env=environment)

    main_sha = _sha256_file(exefs / 'main')
    meta_path = workspace / 'build-meta.json'
    # Completed caches may have pruned sources and contain objects from an older generator.
    # The manual resume path applies only to a build interrupted before writing metadata.
    resume = resume and not meta_path.exists()
    chunks_meta_path = workspace / 'generated/main/main_chunks.json'
    variants_txt = workspace / 'generated/main/cheat_variants.txt'
    pending_build = workspace / '.gamelib-build-in-progress'
    can_incremental = False
    link_changed = False
    if (incremental and not (WINDOWS and pending_build.exists())
            and meta_path.is_file() and chunks_meta_path.is_file() and variants_txt.is_file()):
        try:
            bmeta = json.loads(meta_path.read_text(encoding='utf-8'))
            cmeta = json.loads(chunks_meta_path.read_text(encoding='utf-8'))
            expected_main_objs = [
                workspace / 'objects/main' / (Path(c['file']).stem + '.o') for c in cmeta.get('chunks', [])
            ] + [workspace / 'objects/main/main_table.o']
            can_incremental = (
                bmeta.get('format') == 1
                and bmeta.get('gamelib_id') == GAMELIB_ID
                and bmeta.get('build_key') == build_key
                and bmeta.get('main_sha256') == main_sha
                and (workspace / 'generated/main/main_table.c').is_file()
                and (workspace / 'objects/sdk').is_dir()
                and any((workspace / 'objects/sdk').glob('*.o'))
                and (workspace / 'objects/subsdk0').is_dir()
                and any((workspace / 'objects/subsdk0').glob('*.o'))
                and (workspace / 'objects/entry.o').is_file()
                and all(p.is_file() and p.stat().st_size > 0 for p in expected_main_objs)
            )
            link_changed = WINDOWS and bmeta.get('link_key') != link_key
        except (OSError, ValueError, KeyError):
            can_incremental = False
            link_changed = False

    gen_cmd = _engagegen_cmd(bundle) + ['--workspace', str(workspace),
               '--exefs', str(exefs), '--hle', str(source / 'hle_symbols.txt'),
               '--cheats', resolved_cheats]
    if mods_path and mods_path.is_dir():  # (code mods: tools/modpatch.py)
        gen_cmd += ['--mods', str(mods_path.resolve())]
    if cobalt_needs and cobalt_needs.is_file():
        gen_cmd += ['--cobalt-needs', str(cobalt_needs.resolve())]

    if WINDOWS:
        pending_build.touch()
    dirty_files: list[str] = []
    if can_incremental:
        dirty_marker = workspace / 'dirty_chunks.txt'
        dirty_marker.unlink(missing_ok=True)
        print('Updating code patches / cheats...', flush=True)
        _run_build_command(gen_cmd + ['--update-cheats'], env=environment)
        if dirty_marker.is_file():
            dirty_files = [ln.strip() for ln in dirty_marker.read_text(encoding='utf-8').splitlines() if ln.strip()]
            dirty_marker.unlink(missing_ok=True)
        else:
            can_incremental = False

    if not can_incremental:
        if not (resume and (workspace / 'generated/main').exists() and any((workspace / 'generated/main').glob('*.c'))):
            print('Generating game C sources...', flush=True)
            _run_build_command(gen_cmd, env=environment)

    t_gen = time.monotonic()
    objects = []
    jobs = []
    entry = workspace / 'objects/entry.o'

    if can_incremental:
        cmeta = json.loads(chunks_meta_path.read_text(encoding='utf-8'))
        for c in cmeta.get('chunks', []):
            objects.append(workspace / 'objects/main' / (Path(c['file']).stem + '.o'))
        objects.append(workspace / 'objects/main/main_table.o')
        for mod in ('sdk', 'subsdk0'):
            objects.extend(sorted((workspace / 'objects' / mod).glob('*.o')))
        objects.append(entry)
        for chunk_name in dirty_files:
            cfile = workspace / 'generated/main' / chunk_name
            ofile = workspace / 'objects/main' / (Path(chunk_name).stem + '.o')
            ofile.unlink(missing_ok=True)
            jobs.append((cfile, ofile))
    else:
        for module in ('main', 'sdk', 'subsdk0'):
            for file in sorted((workspace / 'generated' / module).glob('*.c')):
                target = workspace / 'objects' / module / file.with_suffix('.o').name
                target.parent.mkdir(parents=True, exist_ok=True)
                objects.append(target)
                jobs.append((file, target))
        jobs.append((source / 'gamelib_entry.c', entry))
        objects.append(entry)

    # Longest Processing Time (LPT) scheduling: compile largest C units first to prevent tail stalls.
    jobs.sort(key=lambda pair: pair[0].stat().st_size, reverse=True)
    def pick_workers():
        cpus = os.cpu_count() or 4
        avail_mib = 8192
        try:
            with open('/proc/meminfo', 'r', encoding='ascii', errors='ignore') as mf:
                for line in mf:
                    if line.startswith('MemAvailable:'):
                        avail_mib = max(2048, int(line.split()[1]) // 1024)
                        break
        except OSError:
            pass
        # Each zig cc worker uses ~200-350 MB RSS; allow all logical threads when RAM permits.
        return max(1, min(16, cpus, max(4, avail_mib // 450)))
    if jobs:
        workers = min(len(jobs), pick_workers())
        total = len(jobs)
        completed = 0
        progress_lock = threading.Lock()
        print(f'Compiling {total} units (-O1) with {workers} workers (gen {t_gen - t_start:.1f}s)', flush=True)
        def compile_one(pair):
            nonlocal completed
            file, target = pair
            if can_incremental or not resume or not (target.exists() and target.stat().st_size > 0):
                temporary = target.with_suffix('.o.tmp')
                flags = [f'-DGAMELIB_ID="{GAMELIB_ID}"'] if target == entry else []
                _run_build_command(compiler + flags + ['-c', str(file), '-o', str(temporary)], env=environment)
                temporary.replace(target)
            with progress_lock:
                completed += 1
                print(f'Compiling [{completed}/{total}] {file.name}', flush=True)
        with ThreadPoolExecutor(max_workers=workers) as pool:
            futures = [pool.submit(compile_one, pair) for pair in jobs]
            try:
                for future in as_completed(futures): future.result()
            except BaseException:
                for future in futures: future.cancel()
                raise
    else:
        print(f'No code-patching cheat changes detected (gen {t_gen - t_start:.1f}s)', flush=True)

    t_comp = time.monotonic()
    output = workspace / GAME_LIBRARY
    reusable_existing = existing_so and reusable_gamelib(existing_so)
    if can_incremental and not jobs and not link_changed and reusable_existing:
        output = existing_so
    elif not (can_incremental and not jobs and not link_changed and output.is_file()):
        print(f'Linking {output.name}...', flush=True)
        temporary = _sidecar(output, 'tmp')
        response = workspace / 'objects.rsp'
        _write_object_response(response, objects)
        _run_build_command(compiler + ['-shared', '@' + str(response)] + _link_imports(bundle) + ['-o', str(temporary)], env=environment)
        verify_library(temporary)
        temporary.replace(output)
    id_target = _sidecar(output, 'id')
    if not (output == existing_so and id_target.is_file()):
        id_target.write_text(GAMELIB_ID + '\n')
    cheats_out = _sidecar(output, 'cheats')
    if variants_txt.is_file():
        _copy_if_different(variants_txt, cheats_out)
    elif not cheats_out.is_file() or cheats_out.read_text() != '':
        cheats_out.write_text('')
    for src_name, dst_suf in (('hook_points.txt', 'hooks'), ('inline_hooks.txt', 'inline_hooks')):
        src_p = workspace / 'generated/main' / src_name
        dst_p = _sidecar(output, dst_suf)
        if src_p.is_file():
            _copy_if_different(src_p, dst_p)
        elif not dst_p.is_file() or dst_p.read_text() != '':
            dst_p.write_text('')
    meta_path.write_text(json.dumps({
        'format': 1,
        'gamelib_id': GAMELIB_ID,
        'build_key': build_key,
        'link_key': link_key,
        'main_sha256': main_sha,
    }, indent=2), encoding='utf-8')
    if WINDOWS:
        pending_build.unlink()
    t_end = time.monotonic()
    print(f'Built {output.name} in {t_end - t_start:.1f}s (gen {t_gen - t_start:.1f}s, cc {t_comp - t_gen:.1f}s, link {t_end - t_comp:.1f}s)', flush=True)
    return output


if __name__ == '__main__':
    main()
