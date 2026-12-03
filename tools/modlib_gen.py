"""Automatic discovery and C generation for Cobalt (subsdk9) and .nro plugins into engagemods.so."""
from __future__ import annotations

import json
import os
from pathlib import Path
import re
import struct
import zipfile

COBALT_EXEFS_REL = Path('atmosphere/contents/0100A6301214E000/exefs/subsdk9')
COBALT_BASE = 0x7018000000
PLUGIN_BASE_START = 0x7020000000
PLUGIN_BASE_STRIDE = 0x01000000
IL2CPP_INIT_OFFSET = 0x40BC00  # Fire Emblem Engage 2.0.0 main+0x40bc00
MAX_PLUGINS = 28


def _safe_c_id(name: str, used: set[str]) -> str:
    stem = re.sub(r'[^A-Za-z0-9_]', '_', Path(name).stem.lower()).strip('_') or 'plugin'
    if stem[0].isdigit():
        stem = 'p_' + stem
    if stem in ('main', 'sdk', 'subsdk0', 'subsdk9'):
        stem = 'mod_' + stem
    cand = stem
    n = 2
    while cand in used:
        cand = f'{stem}_{n}'
        n += 1
    used.add(cand)
    return cand


def _nro_build_id_bytes(raw: bytes) -> str | None:
    if len(raw) < 0x60 or raw[0x10:0x14] != b'NRO0':
        return None
    return raw[0x40:0x60].rstrip(b'\0').hex()


def _nso_build_id_bytes(raw: bytes) -> str | None:
    if len(raw) < 0x60 or raw[:4] != b'NSO0':
        return None
    return raw[0x40:0x60].rstrip(b'\0').hex()


def find_cobalt_nso(mods_dir: Path | None) -> Path | None:
    """Return the active Cobalt subsdk9 path under mods_dir, or None."""
    if not mods_dir or not mods_dir.is_dir():
        return None
    found = []
    for entry in sorted(mods_dir.iterdir(), key=lambda p: p.name):
        if entry.name.startswith('.') or not entry.is_dir():
            continue
        cand = entry / COBALT_EXEFS_REL
        if cand.is_file():
            found.append(cand)
    return found[0] if found else None


def discover_modules(mods_dir: Path | None, extract_dir: Path) -> list[dict]:
    """Discover active Cobalt subsdk9 and .nro plugins (folders and .zip mods).

    Returns list of dicts: {c_name, name, kind, path, build_id, base}.
    """
    if not mods_dir or not mods_dir.is_dir():
        return []
    modules: list[dict] = []
    used_names: set[str] = set()
    seen_ids: set[str] = set()

    cobalt_path = find_cobalt_nso(mods_dir)
    if cobalt_path is not None:
        raw = cobalt_path.read_bytes()
        bid = _nso_build_id_bytes(raw)
        if bid:
            used_names.add('subsdk9')
            seen_ids.add(bid)
            modules.append({
                'c_name': 'subsdk9',
                'name': 'subsdk9',
                'kind': 'cobalt',
                'path': str(cobalt_path),
                'build_id': bid,
                'base': COBALT_BASE,
            })

    # Collect .nro plugins from enabled mod folders (root and plugins/) and .zip mods
    raw_plugins: list[tuple[str, str, Path]] = []  # (display_name, build_id, on_disk_path)
    extract_dir.mkdir(parents=True, exist_ok=True)
    for entry in sorted(mods_dir.iterdir(), key=lambda p: p.name.lower()):
        if entry.name.startswith('.') or entry.name == '__MACOSX':
            continue
        if entry.is_dir():
            candidates = []
            for child in sorted(entry.iterdir(), key=lambda p: p.name.lower()):
                if child.is_file() and child.suffix.lower() == '.nro':
                    candidates.append(child)
                elif child.is_dir() and child.name.lower() == 'plugins':
                    for sub in sorted(child.iterdir(), key=lambda p: p.name.lower()):
                        if sub.is_file() and sub.suffix.lower() == '.nro':
                            candidates.append(sub)
            for nro in candidates:
                bid = _nro_build_id_bytes(nro.read_bytes()[:0x60])
                if bid and bid not in seen_ids:
                    seen_ids.add(bid)
                    raw_plugins.append((nro.name, bid, nro))
        elif entry.is_file() and entry.suffix.lower() == '.zip':
            try:
                with zipfile.ZipFile(entry) as zf:
                    for info in sorted(zf.infolist(), key=lambda i: i.filename.lower()):
                        if info.is_dir() or not info.filename.lower().endswith('.nro'):
                            continue
                        parts = [p for p in Path(info.filename).parts if p not in ('', '.')]
                        if len(parts) > 2 or any(p.startswith('.') or p == '__MACOSX' for p in parts):
                            continue
                        data = zf.read(info)
                        bid = _nro_build_id_bytes(data[:0x60])
                        if bid and bid not in seen_ids:
                            seen_ids.add(bid)
                            out = extract_dir / f'{bid[:16]}_{Path(info.filename).name}'
                            if not out.is_file() or out.stat().st_size != len(data):
                                out.write_bytes(data)
                            raw_plugins.append((Path(info.filename).name, bid, out))
            except (OSError, zipfile.BadZipFile):
                continue

    for idx, (disp_name, bid, nro_path) in enumerate(raw_plugins[:MAX_PLUGINS]):
        c_name = _safe_c_id(disp_name, used_names)
        modules.append({
            'c_name': c_name,
            'name': c_name,
            'display_name': disp_name,
            'kind': 'nro',
            'path': str(nro_path),
            'build_id': bid,
            'base': PLUGIN_BASE_START + idx * PLUGIN_BASE_STRIDE,
        })
    return modules


def detect_cobalt_hle_lines(nso_path: str | Path) -> list[str]:
    """Return --hle lines for Cobalt's subsdk9, auto-detecting internal exlaunch hook/patch entrypoints."""
    from nso import Nso
    n = Nso(str(nso_path))
    img = bytes(n.image)
    text_end = n.text[0] + n.text[1]
    exports = {name: val for name, _info, shndx, val, _sz in n.syms if shndx and name}

    lines = [
        'A64HookFunction',
        'A64InlineHook',
        'sky_memcpy',
        'getRegionAddress',
        'skyline_tcp_send_raw',
    ]

    def follow_branch(start_off: int, max_insns: int, allow_bl: bool) -> int | None:
        for k in range(max_insns):
            off = start_off + k * 4
            if off + 4 > text_end:
                break
            w = struct.unpack_from('<I', img, off)[0]
            op = w & 0xFC000000
            if op == 0x14000000 or (allow_bl and op == 0x94000000):
                imm = w & 0x03FFFFFF
                if imm & 0x02000000:
                    imm -= 0x04000000
                dst = off + imm * 4
                if 0 <= dst < text_end:
                    return dst
        return None

    seen_offs: set[int] = set()
    specs = (
        ('A64HookFunction', 'exl_hook_func', 16, True),
        ('A64InlineHook', 'A64InlineHook', 4, True),
        ('sky_memcpy', 'sky_memcpy', 4, True),
    )
    for sym, hle_name, limit, allow_bl in specs:
        val = exports.get(sym)
        if val is None:
            continue
        dst = follow_branch(val, limit, allow_bl)
        if dst is not None and dst != val and dst not in seen_offs:
            seen_offs.add(dst)
            lines.append(f'0x{dst:x} {hle_name}')
    return lines


def parse_cobalt_needs(needs_path: str | Path | None) -> tuple[set[int], set[int], dict[int, list[int]]]:
    """Parse cache/cobalt-needs.txt -> (hook_offs, inline_offs, {patch_off: [words]})."""
    hooks: set[int] = set()
    inlines: set[int] = set()
    patches: dict[int, list[int]] = {}
    if not needs_path:
        return hooks, inlines, patches
    p = Path(needs_path)
    if not p.is_file():
        return hooks, inlines, patches
    for raw in p.read_text(encoding='utf-8', errors='replace').splitlines():
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        try:
            if parts[0] == 'hook' and len(parts) == 2:
                hooks.add(int(parts[1], 16))
            elif parts[0] == 'inline' and len(parts) == 2:
                inlines.add(int(parts[1], 16))
            elif parts[0] == 'patch' and len(parts) == 3:
                off = int(parts[1], 16)
                word = int(parts[2], 16)
                ws = patches.setdefault(off, [])
                if word not in ws:
                    ws.append(word)
        except ValueError:
            continue
    return hooks, inlines, patches


def direct_call_targets(main_nso) -> set[int]:
    """Return all module offsets in main's .text that are targeted by a direct B or BL instruction."""
    img = bytes(main_nso.image)
    lo, size = main_nso.text
    hi = lo + size
    targets: set[int] = set()
    unpack = struct.unpack_from
    for off in range(lo, hi, 4):
        w = unpack('<I', img, off)[0]
        op = w & 0xFC000000
        if op == 0x94000000 or op == 0x14000000:  # BL or B
            imm = w & 0x03FFFFFF
            if imm & 0x02000000:
                imm -= 0x04000000
            dst = off + imm * 4
            if lo <= dst < hi:
                targets.add(dst)
    return targets


def partition_main_hooks(main_nso, hook_offs: set[int], cobalt_present: bool) -> tuple[set[int], set[int]]:
    """Split requested main hook offsets into (direct_hooks_to_compile, indirect_only_hooks)."""
    lo, size = main_nso.text
    hi = lo + size
    valid = {off for off in hook_offs if lo <= off < hi and (off & 3) == 0}
    if cobalt_present and lo <= IL2CPP_INIT_OFFSET < hi:
        valid.add(IL2CPP_INIT_OFFSET)
    if not valid:
        return set(), set()
    direct_all = direct_call_targets(main_nso)
    direct = valid & direct_all
    if cobalt_present and lo <= IL2CPP_INIT_OFFSET < hi:
        direct.add(IL2CPP_INIT_OFFSET)
    indirect = valid - direct
    return direct, indirect


def write_modlib_entry(entry_path: Path, modules: list[dict]):
    """Write modlib_entry.c exporting lasmods_tables for all discovered Cobalt/plugin modules."""
    lines = [
        '// Auto-generated entry of engagemods.so (tools/modlib_gen.py).',
        '#include "gamelib.h"',
        '#include "modlib.h"',
        '',
    ]
    for m in modules:
        c = m['c_name']
        lines.append(f'extern const uint64_t {c}_fn_addrs[], {c}_fn_count;')
        lines.append(f'extern const GuestFn {c}_fn_ptrs[];')
    lines.append('')
    lines.append('GAMELIB_EXPORT const ModLibTables *lasmods_tables(void) {')
    if modules:
        lines.append('    static const ModLibModule mods[] = {')
        for m in modules:
            c = m['c_name']
            lines.append(
                f'        {{"{m["name"]}", "{m["build_id"]}", 0x{m["base"]:x}ull, '
                f'{c}_fn_addrs, {c}_fn_ptrs, &{c}_fn_count}},'
            )
        lines.append('    };')
        lines.append(f'    static const ModLibTables t = {{MODLIB_ABI, GAMELIB_ID, {len(modules)}, mods}};')
    else:
        lines.append('    static const ModLibTables t = {MODLIB_ABI, GAMELIB_ID, 0, 0};')
    lines.append('    return &t;')
    lines.append('}')
    content = '\n'.join(lines) + '\n'
    if not entry_path.is_file() or entry_path.read_text(encoding='utf-8') != content:
        entry_path.parent.mkdir(parents=True, exist_ok=True)
        entry_path.write_text(content, encoding='utf-8')


def generate_modlib(workspace: Path, mods_dir: Path | None, simd: str = 'c') -> list[dict]:
    """Generate C sources for Cobalt (subsdk9) and all active .nro plugins into workspace/generated/modlib/."""
    import sys
    import gen

    mod_root = workspace / 'generated/modlib'
    mod_root.mkdir(parents=True, exist_ok=True)
    modules = discover_modules(mods_dir, mod_root / 'extracted-nros')

    orig_argv = sys.argv
    try:
        for m in modules:
            out_dir = mod_root / m['c_name']
            stamp_path = out_dir / '.mod_stamp.json'
            stamp = {'build_id': m['build_id'], 'base': m['base'], 'simd': simd, 'kind': m['kind']}
            hle_path = None
            if m['kind'] == 'cobalt':
                hle_lines = detect_cobalt_hle_lines(m['path'])
                stamp['hle'] = hle_lines
                hle_path = out_dir / 'cobalt_hle.txt'
            if stamp_path.is_file() and (out_dir / f'{m["c_name"]}_table.c').is_file():
                try:
                    if json.loads(stamp_path.read_text(encoding='utf-8')) == stamp:
                        continue
                except (OSError, ValueError):
                    pass
            out_dir.mkdir(parents=True, exist_ok=True)
            cmd = ['gen', m['c_name'], m['path'], f'0x{m["base"]:x}', str(out_dir), '--simd', simd]
            if hle_path is not None:
                hle_path.write_text('\n'.join(stamp['hle']) + '\n', encoding='utf-8')
                cmd += ['--hle', str(hle_path)]
            sys.argv = cmd
            gen.main()
            stamp_path.write_text(json.dumps(stamp, indent=2), encoding='utf-8')
    finally:
        sys.argv = orig_argv

    write_modlib_entry(mod_root / 'modlib_entry.c', modules)
    manifest = {
        'format': 1,
        'modules': [
            {
                'c_name': m['c_name'],
                'name': m['name'],
                'display_name': m.get('display_name', m['name']),
                'kind': m['kind'],
                'build_id': m['build_id'],
                'base': m['base'],
            }
            for m in modules
        ],
    }
    (mod_root / 'modlib_manifest.json').write_text(json.dumps(manifest, indent=2), encoding='utf-8')
    return modules
