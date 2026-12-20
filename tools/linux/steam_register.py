"""Register Fire Emblem: Engage Recomp as a non-Steam shortcut with Steam Deck grid artwork.

Pure-stdlib binary VDF parser/writer for Steam's userdata/<uid>/config/shortcuts.vdf.
Creates a timestamped backup before overwriting shortcuts.vdf and copies artwork from
docs/steam-art/ (or bundled steam-art/ in AppDir) into userdata/<uid>/config/grid/.
"""
from __future__ import annotations

import binascii
import os
from pathlib import Path
import shutil
import struct
import time

APP_NAME = 'Fire Emblem: Engage Recomp'

_TYPE_DICT = 0x00
_TYPE_STR = 0x01
_TYPE_INT = 0x02
_TYPE_END = 0x08


def steam_shortcut_appid(exe: str, appname: str) -> int:
    """Compute Steam's 32-bit unsigned non-Steam shortcut AppID (grid/hero/logo filename stem)."""
    crc = binascii.crc32((exe + appname).encode('utf-8')) & 0xFFFFFFFF
    return (crc | 0x80000000) & 0xFFFFFFFF


def _read_cstr(data: bytes, pos: int) -> tuple[str, int]:
    end = data.find(b'\x00', pos)
    if end < 0:
        raise ValueError('Unterminated string in binary VDF')
    return data[pos:end].decode('utf-8', errors='replace'), end + 1


def parse_binary_vdf(data: bytes) -> dict:
    """Parse Steam binary VDF bytes into nested dicts/strings/ints."""
    if not data:
        return {'shortcuts': {}}

    def parse_dict(pos: int) -> tuple[dict, int]:
        out: dict = {}
        while pos < len(data):
            t = data[pos]
            pos += 1
            if t == _TYPE_END:
                return out, pos
            key, pos = _read_cstr(data, pos)
            if t == _TYPE_DICT:
                val, pos = parse_dict(pos)
                out[key] = val
            elif t == _TYPE_STR:
                val, pos = _read_cstr(data, pos)
                out[key] = val
            elif t == _TYPE_INT:
                if pos + 4 > len(data):
                    raise ValueError('Truncated int32 in binary VDF')
                val = struct.unpack_from('<I', data, pos)[0]
                pos += 4
                out[key] = val
            else:
                raise ValueError(f'Unknown binary VDF type byte: 0x{t:02x}')
        return out, pos

    root, _ = parse_dict(0)
    return root


def dump_binary_vdf(obj: dict) -> bytes:
    """Serialize nested dicts/strings/ints into Steam binary VDF bytes."""
    buf = bytearray()

    def write_dict(d: dict) -> None:
        for k, v in d.items():
            kb = str(k).encode('utf-8') + b'\x00'
            if isinstance(v, dict):
                buf.append(_TYPE_DICT)
                buf.extend(kb)
                write_dict(v)
                buf.append(_TYPE_END)
            elif isinstance(v, int) and not isinstance(v, bool):
                buf.append(_TYPE_INT)
                buf.extend(kb)
                buf.extend(struct.pack('<I', v & 0xFFFFFFFF))
            else:
                buf.append(_TYPE_STR)
                buf.extend(kb)
                buf.extend(str(v).encode('utf-8') + b'\x00')

    write_dict(obj)
    buf.append(_TYPE_END)
    return bytes(buf)


def find_steam_userdata_dirs(steam_root: Path | None = None) -> list[Path]:
    """Return existing Steam userdata/<id> directories."""
    candidates = [steam_root] if steam_root else [
        Path.home() / '.steam/steam/userdata',
        Path.home() / '.local/share/Steam/userdata',
    ]
    seen: set[Path] = set()
    out: list[Path] = []
    for base in candidates:
        if not base or not base.is_dir():
            continue
        real = base.resolve()
        if real in seen:
            continue
        seen.add(real)
        for child in sorted(base.iterdir()):
            if child.is_dir() and child.name.isdigit() and child.name != '0':
                out.append(child)
    return out


def find_art_dir(install_root: Path | None = None) -> Path | None:
    """Locate steam-art/ directory next to this helper, inside AppDir, or in repo docs/."""
    here = Path(__file__).resolve()
    candidates = [
        here.parent / 'steam-art',
        here.parents[2] / 'steam-art',
        here.parents[2] / 'docs' / 'steam-art',
    ]
    if os.environ.get('APPDIR'):
        candidates.insert(0, Path(os.environ['APPDIR']) / 'steam-art')
    if install_root:
        candidates.insert(0, install_root / 'steam-art')
    for c in candidates:
        if c.is_dir() and any(c.glob('*.png')):
            return c
    return None


def _resolve_launch_target(install_root: Path) -> tuple[str, str, str]:
    """Return (Exe, StartDir, LaunchOptions) for the installed launcher script."""
    launcher = install_root / 'Play Engage.sh'
    exe_path = str(launcher if launcher.exists() else install_root)
    quoted = f'"{exe_path}"' if ' ' in exe_path else exe_path
    return quoted, f'"{install_root}"' if ' ' in str(install_root) else str(install_root), ''


def upsert_shortcut(shortcuts_data: dict, *, exe: str, start_dir: str, appname: str = APP_NAME,
                    icon: str = '', launch_options: str = '') -> tuple[dict, int]:
    """Insert or update the Engage Recomp shortcut entry, deduplicating by appname."""
    entries = shortcuts_data.get('shortcuts')
    if not isinstance(entries, dict):
        entries = {}
    kept: list[dict] = []
    existing_tags: dict = {}
    for item in entries.values():
        if not isinstance(item, dict):
            continue
        name = item.get('AppName') or item.get('appname') or ''
        if name == appname:
            if not existing_tags and isinstance(item.get('tags'), dict):
                existing_tags = item['tags']
            continue
        kept.append(item)
    appid = steam_shortcut_appid(exe, appname)
    entry = {
        'appid': appid,
        'AppName': appname,
        'Exe': exe,
        'StartDir': start_dir,
        'icon': icon,
        'ShortcutPath': '',
        'LaunchOptions': launch_options,
        'IsHidden': 0,
        'AllowDesktopConfig': 1,
        'AllowOverlay': 1,
        'OpenVR': 0,
        'Devkit': 0,
        'DevkitGameID': '',
        'DevkitOverrideAppID': 0,
        'LastPlayTime': 0,
        'FlatpakAppID': '',
        'tags': existing_tags,
    }
    kept.append(entry)
    shortcuts_data['shortcuts'] = {str(i): item for i, item in enumerate(kept)}
    return shortcuts_data, appid


def install_grid_art(grid_dir: Path, appid: int, art_dir: Path) -> list[Path]:
    """Copy Steam artwork files into userdata/<uid>/config/grid/ using Steam's naming scheme."""
    mapping = {
        'capsule_600x900.png': f'{appid}p.png',
        'wide_920x430.png': f'{appid}.png',
        'hero_1920x620.png': f'{appid}_hero.png',
        'logo.png': f'{appid}_logo.png',
        'icon.png': f'{appid}_icon.png',
    }
    grid_dir.mkdir(parents=True, exist_ok=True)
    copied: list[Path] = []
    for src_name, dst_name in mapping.items():
        src = art_dir / src_name
        if src.is_file():
            dst = grid_dir / dst_name
            shutil.copy2(src, dst)
            copied.append(dst)
    return copied


def register_in_steam(install_root: Path, *, steam_userdata_root: Path | None = None,
                      art_dir: Path | None = None, copy_art: bool | None = None) -> list[tuple[Path, int]]:
    """Register shortcut + artwork across all discovered Steam userdata accounts."""
    install_root = install_root.expanduser().resolve()
    if copy_art is None:
        copy_art = os.environ.get('ENGAGE_STEAM_ART', '1') != '0'
    if art_dir is None and copy_art:
        art_dir = find_art_dir(install_root)
    users = find_steam_userdata_dirs(steam_userdata_root)
    if not users:
        print('No Steam userdata directories found; skipping Steam shortcut registration.', flush=True)
        return []
    exe, start_dir, launch_opts = _resolve_launch_target(install_root)
    icon_path = ''
    if copy_art and art_dir and (art_dir / 'icon.png').is_file():
        icon_path = str((art_dir / 'icon.png').resolve())
    results: list[tuple[Path, int]] = []
    for udir in users:
        cfg = udir / 'config'
        cfg.mkdir(parents=True, exist_ok=True)
        vdf = cfg / 'shortcuts.vdf'
        if vdf.is_file():
            raw = vdf.read_bytes()
            backup = cfg / f'shortcuts.vdf.bak.{int(time.time())}'
            shutil.copy2(vdf, backup)
            data = parse_binary_vdf(raw)
        else:
            data = {'shortcuts': {}}
        data, appid = upsert_shortcut(
            data, exe=exe, start_dir=start_dir, appname=APP_NAME,
            icon=icon_path, launch_options=launch_opts,
        )
        tmp = vdf.with_suffix('.vdf.tmp')
        tmp.write_bytes(dump_binary_vdf(data))
        os.replace(tmp, vdf)
        if copy_art and art_dir:
            install_grid_art(cfg / 'grid', appid, art_dir)
        results.append((vdf, appid))
        print(f'Registered "{APP_NAME}" in {vdf} (appid={appid})', flush=True)
    return results


if __name__ == '__main__':
    import argparse
    p = argparse.ArgumentParser(description='Register Fire Emblem: Engage Recomp in Steam')
    p.add_argument('--root', type=Path, required=True)
    p.add_argument('--steam-userdata', type=Path, default=None)
    p.add_argument('--art-dir', type=Path, default=None)
    p.add_argument('--no-art', action='store_true')
    args = p.parse_args()
    register_in_steam(args.root, steam_userdata_root=args.steam_userdata,
                      art_dir=args.art_dir, copy_art=not args.no_art)
