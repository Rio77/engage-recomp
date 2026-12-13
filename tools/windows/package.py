"""Assemble and audit the Windows installer from its redistributable inputs."""
from argparse import ArgumentParser
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZipFile, ZIP_DEFLATED

SOURCE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SOURCE / 'tools/linux'))
from audit_engage import audit


def collect_dlls(executable, target, ucrt, ffmpeg):
    objdump = ucrt / 'bin/objdump.exe'
    local = [ffmpeg / 'bin', ucrt / 'bin']
    system = Path(os.environ['SystemRoot']) / 'System32'
    pending = [executable]
    seen = set()
    while pending:
        binary = pending.pop()
        output = subprocess.check_output([str(objdump), '-p', str(binary)], text=True)
        for name in re.findall(r'DLL Name:\s+(\S+)', output, re.IGNORECASE):
            key = name.lower()
            if key in seen:
                continue
            seen.add(key)
            if key == 'vulkan-1.dll' or key.startswith(('api-ms-win-', 'ext-ms-win-')):
                continue
            if re.fullmatch(r'(?:avcodec|avformat|avutil|swscale|swresample)-\d+\.dll', key):
                component = local[0] / name
                if not component.is_file():
                    raise ValueError(f'Missing LGPL FFmpeg library: {name}')
            else:
                component = next((folder / name for folder in local if (folder / name).is_file()), None)
            if component:
                shutil.copy2(component, target / name)
                pending.append(component)
            elif not (system / name).is_file():
                raise ValueError(f'Missing DLL: {name}')
    return seen


def write_zip(root, output):
    with ZipFile(output, 'w', compression=ZIP_DEFLATED, compresslevel=3) as archive:
        for file in sorted(root.rglob('*')):
            if file.is_file():
                archive.write(file, file.relative_to(root).as_posix())


def assemble(args):
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        raise FileExistsError(output)
    with TemporaryDirectory(prefix='engage-package-', dir=output.parent) as work:
        work = Path(work)
        root = work / 'kit'
        runtime = root / 'runtime'
        runtime.mkdir(parents=True)
        for name in ('engage-recomp.exe', 'engage-recomp.dll.a', 'engage-progress.exe'):
            shutil.copy2(args.build / name, runtime / name)
        dlls = collect_dlls(runtime / 'engage-recomp.exe', runtime, args.ucrt, args.ffmpeg)
        if any(re.search(r'x26[45]|xvid|postproc', name) for name in dlls):
            raise ValueError('The runtime imports a GPL FFmpeg dependency')
        shutil.copytree(args.generator, runtime / 'engagegen')
        shutil.copytree(args.zig, runtime / 'zig', ignore=shutil.ignore_patterns(
            'doc', 'docs', 'libcxx', 'libcxxabi', 'libtsan', '.zig-cache'))
        headers = runtime / 'gamelib-src'
        headers.mkdir()
        for relative in ('runtime/cpu.h', 'runtime/simd.h', 'runtime/simd_fp.h',
                         'runtime/gamelib.h', 'runtime/modlib.h', 'tools/gamelib_entry.c',
                         'runtime/hle/hle_symbols.txt'):
            shutil.copy2(SOURCE / relative, headers)
        shutil.copytree(SOURCE / 'tools/shader_prep/data/0100A6301214E000', runtime / 'shader-data')
        for family in ('Baloo2', 'EBGaramond'):
            for font in (SOURCE / 'third_party/fonts' / family).glob('*.ttf'):
                shutil.copy2(font, runtime)
        shutil.copy2(SOURCE / 'docs/icon/engage.png', runtime / 'icon.png')
        shutil.copy2(args.installer, root / 'Install Engage.exe')
        shutil.copy2(args.launcher, runtime / 'Play Engage.exe')
        if args.cloud_helper:
            if not args.rclone or not args.rclone_license:
                raise ValueError('Cloud Save requires rclone and its license')
            shutil.copy2(args.cloud_helper, runtime / 'engage-cloud-save.exe')
            shutil.copy2(args.rclone, runtime / 'rclone.exe')
        shutil.copy2(SOURCE / 'docs/BUILD-windows.md', root / 'README-Windows.md')
        for name in ('LICENSE', 'THIRD_PARTY.md'):
            shutil.copy2(SOURCE / name, root)
        shutil.copytree(args.notices, root / 'licenses')
        if args.cloud_helper:
            shutil.copy2(args.rclone_license, root / 'licenses/rclone-LICENSE.txt')
        audit(SOURCE)
        audit(root, windows_kit=True)
        undefined = subprocess.check_output([str(args.ucrt / 'bin/nm.exe'), '--defined-only',
                                             str(runtime / 'engage-recomp.exe')], text=True)
        if re.search(r'\bf_70[0-9a-f]+\b', undefined):
            raise ValueError('Guest functions are present in the runtime')
        packed = work / 'windows.zip'
        write_zip(root, packed)
        with ZipFile(packed) as archive:
            archive.extractall(work / 'verification')
        audit(work / 'verification', windows_kit=True)
        with packed.open('rb') as stream:
            digest = hashlib.file_digest(stream, 'sha256').hexdigest()
        packed.replace(output)
        output.with_suffix('.zip.sha256').write_text(f'{digest}  {output.name}\n', encoding='ascii')


if __name__ == '__main__':
    parser = ArgumentParser(description=__doc__)
    for option in ('build', 'generator', 'zig', 'installer', 'launcher', 'ucrt', 'ffmpeg', 'notices', 'output'):
        parser.add_argument('--' + option, required=True, type=lambda value: Path(value).resolve())
    parser.add_argument('--cloud-helper', type=lambda value: Path(value).resolve())
    parser.add_argument('--rclone', type=lambda value: Path(value).resolve())
    parser.add_argument('--rclone-license', type=lambda value: Path(value).resolve())
    assemble(parser.parse_args())
