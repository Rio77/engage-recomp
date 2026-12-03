#!/usr/bin/env python3
"""Frozen generator entry point: user-owned Engage modules and guarded patches."""
import argparse
import multiprocessing
import os
from pathlib import Path
import sys


def main():
    multiprocessing.freeze_support()
    parser = argparse.ArgumentParser()
    parser.add_argument('--workspace', type=Path, required=True)
    parser.add_argument('--exefs', type=Path, default=None)
    parser.add_argument('--hle', type=Path, default=None)
    parser.add_argument('--cheats', type=Path, default=None)
    parser.add_argument('--mods', type=Path, default=None)  # <data root>/mods: code mods & Cobalt/plugins
    parser.add_argument('--cobalt-needs', type=Path, default=None)  # <data root>/cache/cobalt-needs.txt
    parser.add_argument('--update-cheats', action='store_true')
    parser.add_argument('--modlib-only', action='store_true')
    args = parser.parse_args()
    workspace = args.workspace.resolve()
    os.environ['PYTHONDONTWRITEBYTECODE'] = '1'
    if args.modlib_only:
        import modlib_gen
        mods_path = args.mods.resolve() if args.mods and args.mods.is_dir() else None
        modlib_gen.generate_modlib(workspace, mods_path, simd='c')
        return
    if not args.exefs or not args.hle:
        parser.error('--exefs and --hle are required unless --modlib-only is set')
    exefs = args.exefs.resolve(strict=True)
    hle = args.hle.resolve(strict=True)
    cheats_path = str(args.cheats.resolve()) if args.cheats else os.devnull
    os.environ['LARECOMP_CHEATS'] = cheats_path
    mods_dir = str(args.mods.resolve()) if args.mods and args.mods.is_dir() else None
    if mods_dir:
        os.environ['LARECOMP_MODS'] = mods_dir
    else:
        os.environ.pop('LARECOMP_MODS', None)
    cobalt_needs = str(args.cobalt_needs.resolve()) if args.cobalt_needs and args.cobalt_needs.is_file() else None
    if cobalt_needs:
        os.environ['LARECOMP_COBALT_NEEDS'] = cobalt_needs
    else:
        os.environ.pop('LARECOMP_COBALT_NEEDS', None)
    # Preflight every module before generating any output.
    from nso import Nso
    if not args.update_cheats:
        for name in ('main', 'sdk', 'subsdk0'):
            Nso(str(exefs / name))
    if Nso(str(exefs / 'main')).build_id != '8c08b9719e085f91847b5e0f935d9488':
        raise ValueError('Expected Fire Emblem Engage 2.0.0')
    import gen
    original = sys.argv
    try:
        if args.update_cheats:
            dirty = gen.update_main_chunks(str(exefs / 'main'), str(workspace / 'generated/main'), cheats_path, simd='c',
                                          mods_dir=mods_dir, cobalt_needs=cobalt_needs)
            if dirty is not None:
                (workspace / 'dirty_chunks.txt').write_text('\n'.join(dirty) + ('\n' if dirty else ''))
                if dirty:
                    dirty_set = set(dirty)
                    import reemit_main_functions as reemit
                    reemit.ROOT = workspace
                    reemit.CHUNKS_FILTER = dirty_set
                    sys.argv = ['reemit', str(exefs / 'main')]
                    reemit.main()
                    import enable_exception_landings as exceptions
                    exceptions.ROOT = workspace
                    exceptions.CHUNKS_FILTER = dirty_set
                    sys.argv = ['exceptions', str(exefs / 'main'), '--all']
                    exceptions.main()
                    import enable_engage_timing as timing
                    timing.ROOT = workspace
                    timing.INSTALL_RUNTIME_HOOK = False
                    timing.CHUNKS_FILTER = dirty_set
                    sys.argv = ['timing', str(exefs / 'main')]
                    timing.main()
                return
            for name in ('sdk', 'subsdk0'):
                Nso(str(exefs / name))

        for name, base in (('main','0x7000000000'),('sdk','0x7008000000'),('subsdk0','0x7010000000')):
            output = workspace / 'generated' / name
            output.mkdir(parents=True, exist_ok=True)
            sys.argv = ['gen', name, str(exefs / name), base, str(output), '--simd', 'c', '--hle', str(hle)]
            gen.main()
        # Re-populate gen.VARIANTS with main's cheats before running main post-passes
        # (sdk/subsdk0 gen.main() cleared gen.VARIANTS above).
        from gen import Module as _Mod
        _m = _Mod('main', str(exefs / 'main'), 0x7000000000, 'c')
        gen.VARIANTS.clear()
        gen.VARIANTS.update((a, ('rando_word', ws)) for a, ws in gen.RANDO_CODE.items())
        for off, ws in gen.main_variants(_m, cheats_path, mods_dir, cobalt_needs=cobalt_needs).items():
            gen.VARIANTS[off] = ('cheat_word', ws)
        gen.HOOK_POINTS.clear()
        gen.INLINE_HOOKS.clear()
        _d, _ind, _inl = gen._cobalt_hook_sets(_m, mods_dir=mods_dir, cobalt_needs=cobalt_needs)
        gen.HOOK_POINTS.update(_d)
        gen.INLINE_HOOKS.update(_inl)
        import patch_sdk_unwind
        sys.argv = ['patch-sdk', str(workspace / 'generated/sdk')]
        patch_sdk_unwind.main()
        import reemit_main_functions as reemit
        reemit.ROOT = workspace
        sys.argv = ['reemit', str(exefs / 'main')]
        reemit.main()
        import enable_exception_landings as exceptions
        exceptions.ROOT = workspace
        sys.argv = ['exceptions', str(exefs / 'main'), '--all']
        exceptions.main()
        import enable_engage_timing as timing
        timing.ROOT = workspace
        timing.INSTALL_RUNTIME_HOOK = False  # bundled runtime already contains this hook
        sys.argv = ['timing', str(exefs / 'main')]
        timing.main()
    finally:
        sys.argv = original


if __name__ == '__main__':
    main()
