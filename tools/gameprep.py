#!/usr/bin/env python3
"""Prepare the real game's Linux modules using a local installation config."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from elfprep import Elf  # noqa: E402
import games  # noqa: E402
import localconfig  # noqa: E402


def plan(config, tool=None):
    game = games.profile(config)
    root = Path(config['linux_root'])
    paths = [p for d in game['lib_dirs'] for p in sorted((root / d).glob('*.so'))]
    # Server-only duplicates of the engine modules (engine_srv.so, ...) that the
    # Source 1 depots ship next to the client ones (Left 4 Dead 2): the client
    # never loads them, so they are not prepared.
    paths = [p for p in paths if not p.name.endswith('_srv.so')]
    # Game libraries that ship in the data depot, not the Linux one (Portal Stories: Mel).
    if game.get('game_lib_dirs'):
        paths += [p for d in game['game_lib_dirs'] for p in sorted((Path(config['game_root']) / d).glob('*.so'))]
    # System libraries the game links dynamically (Portal Stories: Mel's 2021 engine needs
    # libstdc++.so.6 and libgcc_s.so.1): i386 copies from Debian, downloaded by setup.sh into
    # system_lib_dir, recompiled like the game's own modules.
    for name in game.get('system_libs', ()):
        if not config.get('system_lib_dir'):
            raise ValueError(f'{game["name"]} needs {name}: no system_lib_dir in the config (run ./setup.sh --game {game["name"]})')
        lib = Path(config['system_lib_dir']).expanduser() / name
        if not lib.is_file():
            raise ValueError(f'{game["name"]} needs {lib} (run ./setup.sh --game {game["name"]})')
        paths.append(lib)
    # Excluded modules (tools, DXVK...): see tools/games.py.
    excluded = set(game['excluded'])
    if tool:
        if game['name'] != 'portal2':
            raise ValueError('Puzzle Maker compilers require --game portal2')
        excluded |= {'client.so', 'server.so', 'launcher.so', 'matchmaking.so', 'puzzlemaker_dll.so'}
        excluded -= {'bsppack.so', 'vrad_dll.so', 'vvis_dll.so'}
    paths = [p for p in paths if p.name not in excluded]
    order = ['libtier0.so', 'libvstdlib.so', 'libsteam_api.so', 'libtogl.so']
    by_name = {p.name: p for p in paths}
    paths = [by_name.pop(name) for name in order if name in by_name] + sorted(by_name.values())
    result = []
    # vbsp_linux is ET_EXEC and occupies 0x08048000..0x1075e324. Shared
    # libraries must start above it; the game retains its original addresses.
    base = 0x11000000 if tool else 0x10000000
    for p in paths:
        module = Elf(p, base, len(result) + 1)
        extent = max(load[2] + load[5] for load in module.loads)
        result.append((p, base, extent))
        step = 0x1000000 if len(result) <= 2 else 0x100000
        base = (base + extent + step - 1) & ~(step - 1)
    p = root / 'bin/linux32' / f'{tool}_linux' if tool else root / game['program']
    if tool and not p.is_file():
        raise ValueError(f'map compiler missing: {p}')
    if p.is_file():
        # A non-PIE program (ET_EXEC, Portal Stories: Mel's portal2_linux at 0x08048000)
        # keeps its link-time addresses, like the map compiler.
        program_base = 0 if tool or Elf(p, 0, 0).e_type == 2 else base
        module = Elf(p, program_base, len(result) + 1)
        extent = max(load[2] + load[5] for load in module.loads)
        result.append((p, program_base, extent))
        base = max(base, program_base + extent)
    # Match the corresponding RT_VM_BEGIN in runtime/rt.h.
    if base > (0x30000000 if tool else 0x21000000):
        raise ValueError('module plan overlaps reserved guest mmap space')
    return result


def module_hashes(config, modules):
    """{path relative to linux_root: SHA-256} of the modules of `modules`
    (plan()) that come from the Linux depot."""
    root = Path(config['linux_root'])
    hashes = {}
    for path, _, _ in modules:
        try:
            name = path.relative_to(root).as_posix()
        except ValueError:
            continue   # system libraries, game libraries of the data depot (Mel)
        hashes[name] = hashlib.sha256(path.read_bytes()).hexdigest()
    return hashes


def depot_mismatch(config, hashes, tool=None):
    """Depot files of `hashes` (module_hashes()) that are not the pinned
    release of the game's depot file (games.py `depot`): different bytes,
    unexpected modules (an extra module shifts the layout) and missing ones.
    `tool` (vbsp): the map compiler's own set ("tools" in the file).
    ([], None) when the game pins no release."""
    game = games.profile(config)
    if not game.get('depot'):
        return [], None
    pinned = json.loads((games.ROOT / game['depot']).read_text())
    expected = pinned['tools'][tool] if tool else pinned['sha256']
    problems = [name for name, sha in hashes.items() if name in expected and sha != expected[name]]
    problems += [f'{name} (unexpected)' for name in hashes if name not in expected]
    problems += [f'{name} (missing)' for name in expected if name not in hashes]
    return problems, pinned


def depot_message(config, problems, pinned, hashes=None, tool=None):
    """One `error:` line: the installer shows the last one (installer/Installer.swift).
    `hashes` (module_hashes()) adds the start of the found and expected SHA-256
    of changed files, so a report tells an older release from a damaged copy."""
    game = games.profile(config)
    expected = (pinned['tools'][tool] if tool else pinned['sha256']) if hashes else {}
    def shown_name(name):
        if name in expected and name in hashes:
            return f'{Path(name).name} [sha256 {hashes[name][:8]}, expected {expected[name][:8]}]'
        return Path(name).name
    shown = ', '.join(shown_name(name) for name in problems[:6]) + (', ...' if len(problems) > 6 else '')
    command = f'download_depot {game["steam_appid"]} {pinned["depot_id"]} {pinned["manifest"]}'
    depot = f'depot_{pinned["depot_id"]}'
    return (f'error: the Linux binaries in {config["linux_root"]} are not the release this checkout supports '
            f'(changed: {shown}; a newer release needs its roots ported with tools/port_roots.py). '
            f'Get the supported release: open '
            f'steam://open/console, type "{command}", wait for "Depot download complete", then build again '
            f'(./setup.sh takes linux_root from config/local.json first: pass it the downloaded {depot} '
            f'folder as its second argument). If the same files are still reported after that download, the folder '
            f'probably holds a stale or damaged copy: quit Steam, move the {depot} folder and the '
            f'state_{game["steam_appid"]}_{pinned["depot_id"]}.patch file next to it out of the way, and download again. '
            f'P2_ANY_DEPOT=1 skips this check.\n')


def prep_problem(config, prep_dir):
    """Error line when the prepared modules in `prep_dir` (plan.json written
    by main()) are not the pinned release, None when they are or the game
    pins none: build_game.py and build_ios.py check it, so prep made before
    the check, or from another release, never reaches the lift."""
    if os.environ.get('P2_ANY_DEPOT') or not games.profile(config).get('depot'):
        return None
    try:
        entries = json.loads((Path(prep_dir) / 'plan.json').read_text())
        valid = isinstance(entries, list) and entries and all(
            isinstance(e, dict) and isinstance(e.get('sha256'), str) for e in entries)
    except (OSError, ValueError):
        valid = False
    if not valid:
        return (f'error: {prep_dir} was prepared without the depot check (or its preparation did not finish): '
                f'run python3 tools/gameprep.py --game {games.profile(config)["name"]} first\n')
    hashes = {e['depot_path']: e['sha256'] for e in entries if 'depot_path' in e}
    problems, pinned = depot_mismatch(config, hashes, entries[0].get('tool'))
    if not problems:
        return None
    # The hashes are those of the files prepared then, maybe from another folder than
    # linux_root today: name the preparation, and gameprep.py checks the current folder.
    shown = ', '.join(Path(name).name for name in problems[:6]) + (', ...' if len(problems) > 6 else '')
    return (f'error: {prep_dir} was prepared from Linux binaries that are not the release this checkout supports '
            f'(changed: {shown}): run python3 tools/gameprep.py --game {games.profile(config)["name"]} again; '
            f'it checks the binaries in {config["linux_root"]}\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    games.add_argument(parser)
    parser.add_argument('--tool', choices=('vbsp',), help='prepare the Portal 2 map compiler host')
    parser.add_argument('--config', type=Path, default=localconfig.DEFAULT_PATH)
    parser.add_argument('--out', type=Path, help='default: <build_dir>/prep of the game (tools/games.py)')
    args = parser.parse_args()
    config = localconfig.game_config(localconfig.load(args.config), args.game)
    if not config.get('linux_root'):
        parser.exit(1, f'no linux_root for {config["game"]} in {args.config}: run ./setup.sh --game {config["game"]}\n')
    default_build = 'build/tools/vbsp' if args.tool else games.profile(config)['build_dir']
    args.out = args.out or games.ROOT / default_build / 'prep'
    modules = plan(config, args.tool)
    hashes = module_hashes(config, modules)
    if not os.environ.get('P2_ANY_DEPOT'):
        problems, pinned = depot_mismatch(config, hashes, args.tool)
        if problems:
            parser.exit(1, depot_message(config, problems, pinned, hashes, args.tool))
    args.out.mkdir(parents=True, exist_ok=True)
    # The record of what was prepared goes away first and comes back once elfprep
    # succeeded: an interrupted preparation never passes prep_problem().
    (args.out / 'plan.json').unlink(missing_ok=True)
    root = Path(config['linux_root'])
    def entry(p, base, size):
        result = {'path': str(p), 'base': hex(base), 'size': size}
        if args.tool: result['tool'] = args.tool   # map compiler: its own pinned set
        name = next((n for n in hashes if root / n == p), None)
        if name: result.update(depot_path=name, sha256=hashes[name])
        else: result['sha256'] = hashlib.sha256(p.read_bytes()).hexdigest()
        return result
    record = json.dumps([entry(*m) for m in modules], indent=2) + '\n'
    command = [sys.executable, str(Path(__file__).with_name('elfprep.py')), '--out', str(args.out),
               '--program', f'{args.tool}_linux' if args.tool else games.profile(config)['program']]
    command.extend(f'{p}@{base:#x}' for p, base, _ in modules)
    subprocess.run(command, check=True)
    (args.out / 'plan.json').write_text(record)


if __name__ == '__main__':
    main()
