"""Code mods for the game's main module: IPS / IPS32 and IPSwitch .pchtxt patches in <data root>/mods/<mod>/.

Where they come from (both are read):
- Atmosphere (exefs_patches): <mod>/.../<build id>.ips, the build id in hex (trailing zeros optional). Only main's
  build id (Engage 2.0.0) is used; patches for other modules or versions are listed as ignored.
- Cobalt: *.ips at the mod's root, any name (Cobalt applies them to main).
- IPSwitch: *.pchtxt anywhere in the mod, the blocks whose @nsobid is main's.
A folder whose name starts with '.' is switched off (as Cobalt does). Mods apply in name order; where two patch the
same byte, the later one wins.

Offsets in these files count the NSO's 0x100-byte header (Atmosphere's convention): module offset = offset - 0x100.

A patch is classified by what it writes (runtime/hle/modpatch.c does the same at load):
- data (.rodata / .data): written into memory when the game loads; nothing to compile.
- code (.text): the recompiled code is C, so each patched instruction is compiled in as a variant beside the
  original (as the code-patching cheats are: tools/cheats.py) and picked while the mod is on. A mod whose code
  isn't compiled in yet isn't applied until a rebuild (F1 > Quit > Close and Rebuild); the game says so.
"""
import os
import re

MAIN_BUILD_ID = '8c08b9719e085f91847b5e0f935d9488'
NSO_HEADER = 0x100


def _pad_id(h):
    return h.lower().ljust(64, '0')


def parse_ips(data):
    """[(offset, bytes)] of an IPS ('PATCH' .. 'EOF', 3-byte offsets) or IPS32 ('IPS32' .. 'EEOF') file."""
    if data[:5] == b'IPS32':
        width, end, pos = 4, b'EEOF', 5
    elif data[:5] == b'PATCH':
        width, end, pos = 3, b'EOF', 5
    else:
        raise ValueError('not an IPS file')
    out = []
    while True:
        if data[pos:pos + len(end)] == end:  # (a truncation size may follow: not used for NSOs)
            break
        if pos + width + 2 > len(data):
            raise ValueError('truncated IPS file')
        off = int.from_bytes(data[pos:pos + width], 'big')
        size = int.from_bytes(data[pos + width:pos + width + 2], 'big')
        pos += width + 2
        if size:
            if pos + size > len(data):
                raise ValueError('truncated IPS record')
            out.append((off, bytes(data[pos:pos + size])))
            pos += size
        else:  # RLE: 2-byte count, 1 byte value
            if pos + 3 > len(data):
                raise ValueError('truncated IPS RLE record')
            count = int.from_bytes(data[pos:pos + 2], 'big')
            out.append((off, bytes([data[pos + 2]]) * count))
            pos += 3
    return out


def parse_pchtxt(text, build_id=MAIN_BUILD_ID):
    """[(offset counting the NSO header, bytes)] of the enabled patches of a .pchtxt for that build id; None if the
    file names another build id."""
    out, enabled, shift, nsobid = [], False, 0, None
    for raw in text.splitlines():
        line = raw.split('//', 1)[0].strip()
        if not line or line.startswith('#'):
            continue
        if line.startswith('@'):
            low = line.lower()
            if low.startswith('@nsobid-'):
                nsobid = line[8:].strip()
                if _pad_id(nsobid) != _pad_id(build_id):
                    return None
            elif low.startswith('@flag'):
                parts = line.split()
                if len(parts) >= 3 and parts[1].lower() == 'offset_shift':
                    shift = int(parts[2], 0)
            elif low == '@enabled':
                enabled = True
            elif low == '@disabled':
                enabled = False
            elif low == '@stop':
                break
            continue
        if not enabled:
            continue
        m = re.match(r'^([0-9A-Fa-f]+)\s+(.+)$', line)
        if not m:
            continue
        off, value = int(m.group(1), 16) + shift, m.group(2).strip()
        if value.startswith('"'):
            s = value[1:value.rindex('"')] if value.count('"') >= 2 else value[1:]
            data = s.encode('utf-8').decode('unicode_escape').encode('latin-1') + b'\0'
        else:
            value = value.split()[0]
            if len(value) % 2:
                continue
            data = bytes.fromhex(value)
        out.append((off, data))
    if nsobid is None:
        return None
    return out


class Mod:
    def __init__(self, name):
        self.name = name
        self.on = True      # False: its folder's name starts with a dot (switched off; F1 > Mods switches it)
        self.files = []     # patch files used (relative to the mod)
        self.ignored = []   # (file, why): patches for other modules / versions, unreadable files
        self.patches = []   # (module offset, bytes), in file order


def _hex_stem(stem):
    return 16 <= len(stem) <= 64 and re.fullmatch(r'[0-9A-Fa-f]+', stem) is not None


def scan_mods(mods_dir, build_id=MAIN_BUILD_ID, include_off=False):
    """[Mod] for each mod folder in mods_dir switched on (and, with include_off, the switched-off ones too: their folder
    starts with a dot; Mod.name without it), in name order. Zipped mods aren't read."""
    mods = []
    if not mods_dir or not os.path.isdir(mods_dir):
        return mods
    for folder in sorted(os.listdir(mods_dir), key=lambda f: f[1:] if f.startswith('.') else f):
        root = os.path.join(mods_dir, folder)
        off = folder.startswith('.')
        name = folder[1:] if off else folder
        if (off and not include_off) or not name or name == '__MACOSX' or not os.path.isdir(root):
            continue  # (__MACOSX: the Finder's resource forks in zips made on a Mac)
        mod = Mod(name)
        mod.on = not off
        seen = set()  # the same patch file again (root and exefs/, as GameBanana zips ship it) is skipped
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = sorted(d for d in dirnames if not d.startswith('.') and d != '__MACOSX')
            for fn in sorted(filenames):
                path = os.path.join(dirpath, fn)
                rel = os.path.relpath(path, root)
                stem, ext = os.path.splitext(fn)
                ext = ext.lower()
                try:
                    if ext == '.ips':
                        if _hex_stem(stem):
                            if _pad_id(stem) != _pad_id(build_id):
                                mod.ignored.append((rel, 'for another module or game version'))
                                continue
                        elif dirpath != root:
                            continue  # (Cobalt reads a named .ips only at the mod's root)
                        with open(path, 'rb') as f:
                            raw = f.read()
                        if raw in seen:
                            continue
                        seen.add(raw)
                        recs = parse_ips(raw)
                    elif ext == '.pchtxt':
                        with open(path, 'rb') as f:
                            raw = f.read()
                        if raw in seen:
                            continue
                        seen.add(raw)
                        recs = parse_pchtxt(raw.decode('utf-8', errors='replace'), build_id)
                        if recs is None:
                            mod.ignored.append((rel, 'for another module or game version'))
                            continue
                    else:
                        continue
                except (OSError, ValueError) as e:
                    mod.ignored.append((rel, str(e)))
                    continue
                mod.files.append(rel)
                mod.patches += [(off - NSO_HEADER, data) for off, data in recs]
        if mod.files or mod.ignored:
            mods.append(mod)
    return mods


def overlay(mods, image):
    """{module offset: byte} of the final bytes the enabled mods write (later mods win)."""
    out = {}
    for mod in mods:
        for off, data in mod.patches:
            for i, b in enumerate(data):
                if 0 <= off + i < len(image):
                    out[off + i] = b
    return out


def classify(mod, text, size):
    """(code bytes, data bytes, outside bytes) a mod writes: text = (offset, size) of .text, size = the image's."""
    code = data = outside = 0
    lo, hi = text[0], text[0] + text[1]
    for off, d in mod.patches:
        for i in range(len(d)):
            a = off + i
            if lo <= a < hi:
                code += 1
            elif 0 <= a < size:
                data += 1
            else:
                outside += 1
    return code, data, outside


def code_words(mods, text, image):
    """{module offset: instruction word} for the .text words the mods change (aligned words, unpatched bytes kept)."""
    lo, hi = text[0], text[0] + text[1]
    final = overlay(mods, image)
    words = {}
    for a in sorted(final):
        if not lo <= a < hi:
            continue
        w = a & ~3
        if w in words:
            continue
        bs = bytes(final.get(w + i, image[w + i]) for i in range(4))
        if bs != bytes(image[w:w + 4]):
            words[w] = int.from_bytes(bs, 'little')
    return words


def code_variants(mods_dir, nso):
    """{module offset: [word]} for main's code mods, merged with the cheats' variants by the generator."""
    if not mods_dir:
        return {}
    mods = scan_mods(mods_dir, nso.build_id, include_off=True)
    out = {off: [w] for off, w in code_words([m for m in mods if m.on], nso.text, nso.image).items()}
    for m in mods:  # (a switched-off one on its own: switching it on in F1 needs no rebuild)
        if not m.on:
            for off, w in code_words([m], nso.text, nso.image).items():
                if w not in out.setdefault(off, []):
                    out[off].append(w)
    return out


def branch_target(word, pc):
    """The target of a direct branch instruction (B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ) at pc, else None."""
    def sext(v, bits):
        return v - (1 << bits) if v & (1 << (bits - 1)) else v
    if (word & 0x7C000000) == 0x14000000:  # B / BL
        return pc + sext(word & 0x3FFFFFF, 26) * 4
    if (word & 0xFF000010) == 0x54000000:  # B.cond
        return pc + sext((word >> 5) & 0x7FFFF, 19) * 4
    if (word & 0x7E000000) == 0x34000000:  # CBZ / CBNZ
        return pc + sext((word >> 5) & 0x7FFFF, 19) * 4
    if (word & 0x7E000000) == 0x36000000:  # TBZ / TBNZ
        return pc + sext((word >> 5) & 0x3FFF, 14) * 4
    return None
