"""Collect licenses and corresponding sources for the Windows kit."""
from argparse import ArgumentParser
from importlib import metadata
import hashlib
import json
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from zipfile import ZIP_DEFLATED, ZipFile

SOURCE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SOURCE / 'tools/linux'))
from audit_engage import audit


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def unicorn_source(out, notices):
    version = metadata.version('unicorn')
    with urllib.request.urlopen(f'https://pypi.org/pypi/unicorn/{version}/json', timeout=60) as response:
        package = next(item for item in json.load(response)['urls'] if item['packagetype'] == 'sdist')
    path = out / Path(package['filename']).name
    if not path.is_file() or digest(path) != package['digests']['sha256']:
        temporary = path.with_suffix('.part')
        with urllib.request.urlopen(package['url'], timeout=120) as response, temporary.open('wb') as stream:
            shutil.copyfileobj(response, stream)
        if digest(temporary) != package['digests']['sha256']:
            raise ValueError('Unicorn source checksum mismatch')
        temporary.replace(path)
    with tarfile.open(path) as archive:
        members = archive.getmembers()
        if not any('/qemu/' in m.name and m.name.endswith('.c') for m in members):
            raise ValueError('Unicorn source archive is missing the core engine')
        for entry in members:
            relative = PurePosixPath(entry.name)
            if (entry.isfile() and not relative.is_absolute() and '..' not in relative.parts
                    and relative.name.lower().startswith(('copying', 'license', 'notice', 'copyright'))):
                target = notices.joinpath(*relative.parts)
                target.parent.mkdir(parents=True, exist_ok=True)
                with archive.extractfile(entry) as source, target.open('wb') as stream:
                    shutil.copyfileobj(source, stream)
    return path


def collect(args):
    args.notices.mkdir(parents=True, exist_ok=True)
    args.output.mkdir(parents=True, exist_ok=True)
    licenses = args.ucrt / 'share/licenses'
    for name in ('SDL3', 'shaderc', 'glslang', 'spirv-tools', 'spirv-headers', 'libgcc', 'gcc',
                 'libwinpthread', 'libiconv', 'vulkan-memory-allocator', 'vulkan-headers'):
        shutil.copytree(licenses / name, args.notices / name, dirs_exist_ok=True)
    shutil.copy2(Path(sys.base_prefix) / 'LICENSE.txt', args.notices / 'Python-LICENSE.txt')
    for license_file in (Path(sys.base_prefix) / 'tcl').rglob('license.terms'):
        target = args.notices / 'Tcl-Tk' / license_file.relative_to(Path(sys.base_prefix) / 'tcl')
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(license_file, target)
    for name in ('capstone', 'unicorn', 'lz4', 'pyinstaller'):
        distribution = metadata.distribution(name)
        target = args.notices / name
        target.mkdir(exist_ok=True)
        for entry in distribution.files or ():
            if entry.name.lower().startswith(('license', 'copying', 'notice', 'copyright')) and '..' not in entry.parts:
                shutil.copy2(distribution.locate_file(entry), target / entry.name)
    for family in ('Baloo2', 'EBGaramond'):
        shutil.copy2(SOURCE / 'third_party/fonts' / family / 'OFL.txt', args.notices / (family + '-OFL.txt'))
    ffmpeg = args.ffmpeg / 'src/ffmpeg-9.0.2.tar.xz'
    if digest(ffmpeg) != '8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e':
        raise ValueError('FFmpeg source checksum mismatch')
    shutil.copy2(ffmpeg, args.output)
    for entry in (args.ffmpeg / 'src/ffmpeg').glob('COPYING*'):
        shutil.copy2(entry, args.notices / ('FFmpeg-' + entry.name))
    unicorn = unicorn_source(args.output, args.notices / 'unicorn-sources')
    audit(SOURCE)
    files = subprocess.check_output(['git', '-C', str(SOURCE), 'ls-files', '-co',
                                     '--exclude-standard', '-z']).decode('utf-8').split('\0')
    archive = args.output / 'engage-recomp-windows-sources.zip'
    with ZipFile(archive, 'w', compression=ZIP_DEFLATED, compresslevel=3) as sources:
        for relative in sorted(set(files) - {''}):
            file = SOURCE / relative
            if file.is_file() and not file.is_symlink():
                sources.write(file, relative)
    archives = (args.output / ffmpeg.name, unicorn, archive)
    (args.output / 'SHA256SUMS').write_text(
        ''.join(f'{digest(path)}  {path.name}\n' for path in archives), encoding='ascii')


if __name__ == '__main__':
    parser = ArgumentParser(description=__doc__)
    for name in ('ucrt', 'ffmpeg', 'notices', 'output'):
        parser.add_argument('--' + name, required=True, type=Path)
    collect(parser.parse_args())
