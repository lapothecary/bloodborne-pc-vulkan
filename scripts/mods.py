#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 bbport contributors
# SPDX-License-Identifier: GPL-2.0-or-later
"""Merge loose-file mods through links, preserving the original game and mod files."""
import argparse
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import game_check

# Top-level folders of the game's dvdroot_ps4: a mod made of these is a dvdroot_ps4 itself (adhoc:
# the debug menu's fonts, which the retail game does not ship).
GAME_FOLDERS = {'action', 'adhoc', 'chr', 'event', 'facegen', 'font', 'map', 'menu', 'movie', 'msg', 'mtd',
                'obj', 'other', 'param', 'paramdef', 'parts', 'remo', 'script', 'sfx', 'shader',
                'sound'}
# The retail releases' folder names (game_check.py SUPPORTED_TITLES), as a mod's wrapper folder.
SERIALS = ('CUSA03173', 'CUSA00900', 'CUSA00207', 'CUSA00208', 'CUSA00299', 'CUSA01363',
           'CUSA03179', 'CUSA03014', 'CUSA03023')


def child(folder, name):
    """`name` inside `folder`, matching an existing entry case-insensitively (mods made on
    Windows often differ from the game's lower-case names)."""
    folder = Path(folder)
    for entry in (folder.iterdir() if folder.is_dir() else ()):
        if entry.name.casefold() == name.casefold():
            return entry
    return folder / name


def content_root(folder):
    """(root, prefix): where a mod's files are and the game path they go to, or None.

    Accepted layouts: <mod>/dvdroot_ps4, <mod>/app0/dvdroot_ps4, <mod>/<serial>/dvdroot_ps4 (CUSA03173, CUSA00900, ...),
    one wrapper folder around any of these (an archive extracted into a folder of its name), and
    the game's folders without dvdroot_ps4 (<mod>/chr, <mod>/parts, ...)."""
    folder = Path(folder)
    if not folder.is_dir():
        return None
    for wrapper in ('', 'app0', *SERIALS):
        base = child(folder, wrapper) if wrapper else folder
        dvdroot = child(base, 'dvdroot_ps4')
        if dvdroot.is_dir():
            return base, ''
    entries = [e for e in folder.iterdir() if not e.name.startswith('.')]
    folders = [e for e in entries if e.is_dir()]
    if folders and all(e.name.casefold() in GAME_FOLDERS for e in folders):
        return folder, 'dvdroot_ps4'
    if len(folders) == 1 and not [e for e in entries if e.is_file() and
                                  e.suffix.casefold() not in ('.txt', '.md', '.jpg', '.png', '.ini')]:
        return content_root(folders[0])
    return None


def discover(root):
    """Named mods: folders of `root` with an accepted layout (content_root).
    Skips hidden folders and launcher-disabled folders ending with `.disabled` (refs #43)."""
    root = Path(root)
    if not root.is_dir():
        return []
    return sorted(
        (
            p.name
            for p in root.iterdir()
            if p.is_dir()
            and not p.name.startswith('.')
            and not p.name.casefold().endswith('.disabled')
            and content_root(p)
        ),
        key=lambda name: (name.casefold(), name),
    )


def selected(root, config):
    available = discover(root)
    if not config or not Path(config).is_file():
        return available
    settings = json.loads(Path(config).read_text(encoding='utf-8'))
    disabled_names = settings.get('disabled', [])
    if not isinstance(disabled_names, list) or not all(isinstance(n, str) for n in disabled_names):
        raise ValueError('Disabled mods must be a list of folder names')
    disabled = set(disabled_names)
    order = settings.get('order', [])
    if not isinstance(order, list) or not all(isinstance(n, str) for n in order):
        raise ValueError('Mod order must be a list of folder names')
    # New folders are enabled automatically and appended in alphabetical order.
    return list(dict.fromkeys(n for n in [*order, *available]
                             if n in available and n not in disabled))


def mod_files(folder):
    """(game path, source) of every file a mod replaces or adds under dvdroot_ps4."""
    layout = content_root(folder)
    if not layout:
        raise ValueError(f'{folder}: expected dvdroot_ps4 (or chr/, parts/, ...) inside the mod folder')
    root, prefix = layout
    root = root.resolve()
    for directory, folders, files in os.walk(root, followlinks=False):
        directory = Path(directory)
        for name in [*folders, *files]:
            if (directory / name).is_symlink():
                raise ValueError(f'Mod symlinks are unsupported: {directory / name}')
        for name in sorted(files):
            source = directory / name
            relative = Path(prefix) / source.relative_to(root) if prefix else source.relative_to(root)
            # Readme/metadata stay outside the mounted game. This loader handles assets;
            # executable patches use the existing patch compiler, with address validation.
            if relative.parts[0].casefold() != 'dvdroot_ps4':
                if relative.parts[0].casefold() in ('eboot.bin', 'sce_module', 'sce_sys'):
                    raise ValueError(f'Executable/system replacement is unsupported: {source}')
                continue
            if not source.is_file():
                raise ValueError(f'Not a regular mod file: {source}')
            yield relative, source


# The overlay's links and what they point to. Windows without the symbolic link privilege
# (Developer Mode off) gets directory junctions and hard links (copies across volumes) instead,
# which is_symlink() does not see: this table does.
LINKS = {}
_SYMLINK_SUPPORTED = None


def make_link(link, target):
    """link -> target: a symbolic link, else (Windows) a junction for a folder, a hard link or a
    copy for a file."""
    global _SYMLINK_SUPPORTED
    is_dir = target.is_dir()
    if _SYMLINK_SUPPORTED is not False:
        try:
            link.symlink_to(target, target_is_directory=is_dir)
            _SYMLINK_SUPPORTED = True
            LINKS[link] = target
            return
        except OSError as exc:
            if os.name != 'nt':
                raise
            if getattr(exc, 'winerror', None) == 1314:
                _SYMLINK_SUPPORTED = False
    if is_dir:
        import _winapi
        _winapi.CreateJunction(str(target), str(link))
    else:
        try:
            os.link(target, link)
        except OSError:
            shutil.copy2(target, link)
    LINKS[link] = target


def is_link(path):
    return path in LINKS or path.is_symlink()


def unlink(path):
    """Removes a link, never what it points to (a junction is removed as a folder entry)."""
    LINKS.pop(path, None)
    if path.is_dir() and not path.is_symlink():
        os.rmdir(path)
    else:
        path.unlink()


def expand(directory):
    """Materialize one directory level; never write through a directory link."""
    if is_link(directory):
        target = LINKS.get(directory) or directory.resolve(strict=True)
        if not target.is_dir():
            raise ValueError(f'File/directory conflict at {directory.name}')
        unlink(directory)
        directory.mkdir()
        for entry in target.iterdir():
            make_link(directory / entry.name, entry)
    elif directory.exists() and not directory.is_dir():
        raise ValueError(f'File/directory conflict at {directory.name}')
    else:
        directory.mkdir(exist_ok=True)


def merge_patch_tree(dest_dir, src_dir, base_game):
    """Overlay a PS4 update folder (eboot.bin, sce_sys, sce_module, dvdroot_ps4) onto dest_dir.
    Subdirectories absent from dest_dir are linked as a single directory link/junction."""
    replaced = added = 0
    for entry in sorted(src_dir.iterdir(), key=lambda p: p.name):
        if entry.is_symlink():
            raise ValueError(f'Patch symlinks are unsupported: {entry}')
        target = child(dest_dir, entry.name)
        if entry.is_dir():
            if not is_link(target) and not target.exists():
                make_link(target, entry)
                added += 1
            else:
                expand(target)
                r, a = merge_patch_tree(target, entry, base_game)
                replaced += r
                added += a
        elif entry.is_file():
            if is_link(target):
                target_dest = LINKS.get(target) or target.resolve()
                if target_dest.is_dir():
                    raise ValueError(f'File/directory conflict: {entry}')
                replaced += target_dest.is_relative_to(base_game)
                unlink(target)
            elif target.exists():
                raise ValueError(f'File/directory conflict: {entry}')
            else:
                added += 1
            make_link(target, entry)
    return replaced, added


def _is_reparse_or_link(path: Path) -> bool:
    """True for symlinks AND Windows NTFS directory junctions (which Python <3.12 is_symlink misses)."""
    try:
        if path.is_symlink():
            return True
        if os.name == 'nt':
            st = os.lstat(path)
            if getattr(st, 'st_file_attributes', 0) & 0x0400:  # FILE_ATTRIBUTE_REPARSE_POINT
                return True
            if hasattr(path, 'is_junction') and path.is_junction():
                return True
    except OSError:
        pass
    return False


def remove_overlay(path):
    """Safely remove a mod-game-* overlay tree without ever traversing symlinks or NTFS junctions."""
    path = Path(path)
    if not path.exists() and not _is_reparse_or_link(path):
        return
    if _is_reparse_or_link(path):
        try:
            if path.is_dir() and not path.is_symlink():
                os.rmdir(path)
            else:
                path.unlink()
        except OSError:
            pass
        return
    if path.is_dir():
        try:
            for entry in list(path.iterdir()):
                remove_overlay(entry)
            os.rmdir(path)
        except OSError:
            shutil.rmtree(path, ignore_errors=True)
    else:
        try:
            path.unlink()
        except OSError:
            pass


def cleanup_stale_overlays(out):
    """Remove leftover mod-game-* overlay directories inside `out` (refs #43)."""
    out = Path(out)
    if not out.is_dir():
        return
    for old_mod in list(out.glob('mod-game-*')):
        remove_overlay(old_mod)


def build_overlay(game, out, mods, patch=None):
    if patch is None:
        base_cand, patch_cand = game_check.resolve_patch_pair(game)
        if patch_cand is not None:
            game, patch = base_cand, patch_cand
    game = Path(game).resolve(strict=True)
    if patch is not None:
        patch = Path(patch).resolve(strict=True)
    replacements = []
    owners = {}
    for name, root in mods:
        count = 0
        for relative, source in mod_files(root):
            key = relative.as_posix().casefold()
            if key in owners:
                print(f'Mods: {relative}: {owners[key]} -> {name}', file=sys.stderr)
            owners[key] = name
            replacements.append((relative, source))
            count += 1
        print(f'Mods: {name}: {count} files', file=sys.stderr)
    if not replacements and patch is None:
        return game
    out = Path(out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    overlay = Path(tempfile.mkdtemp(prefix='mod-game-', dir=out))
    try:
        for entry in game.iterdir():
            make_link(overlay / entry.name, entry)
        if patch is not None:
            p_replaced, p_added = merge_patch_tree(overlay, patch, game)
            print(f'Update: {patch.name} overlaid on {game.name} ({p_replaced} files replaced, {p_added} added)',
                  file=sys.stderr)
        replaced = added = 0
        for relative, source in replacements:
            # Each component takes the game's spelling when it exists in another case.
            parent = overlay
            for part in relative.parts[:-1]:
                parent = child(parent, part)
                expand(parent)
            destination = child(parent, relative.parts[-1])
            if is_link(destination):
                prev = LINKS.get(destination) or destination.resolve()
                replaced += prev.is_relative_to(game) or (patch is not None and prev.is_relative_to(patch))
                unlink(destination)
            elif destination.exists():
                raise ValueError(f'File/directory conflict: {relative}')
            else:
                added += 1
            make_link(destination, source)
        if replacements:
            print(f'Mods: {replaced} game files replaced, {added} added', file=sys.stderr)
        return overlay
    except BaseException:
        remove_overlay(overlay)
        raise


def backup_saves(saves, state, mods):
    """Issue #212: the game drops a mod's items from a save loaded without that mod (their ids are
    unknown), and the next autosave keeps them dropped. When the set of mods differs from the last
    launch's, the saves are copied first (the newest 5 copies are kept, beside the saves)."""
    saves, state = Path(saves), Path(state)
    now = '\n'.join(mods)
    before = state.read_text(encoding='utf-8') if state.is_file() else None
    if before == now:
        return
    if (before is not None or mods) and saves.is_dir() and any(saves.iterdir()):
        backups = saves.parent / 'savedata-backups'
        target = backups / time.strftime('%Y%m%d-%H%M%S')
        shutil.copytree(saves, target, symlinks=True)
        print(f'Mods: the set of mods changed; saves copied to {target}', file=sys.stderr)
        for old in sorted(p for p in backups.iterdir() if p.is_dir())[:-5]:
            shutil.rmtree(old)
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(now, encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--mods-dir', required=True, type=Path)
    parser.add_argument('--config', type=Path)
    parser.add_argument('--enabled', choices=('0', '1'), default='1')
    parser.add_argument('--saves', type=Path, help='the save folder, copied when the set of mods changes')
    parser.add_argument('--state', type=Path, help='where the last launch\'s set of mods is kept')
    parser.add_argument('--extra-mod', action='append', default=[], type=Path,
                        help='extra read-only overlay folder (e.g. Yharnam Together patched boss events)')
    args = parser.parse_args()
    base_game, patch_game = game_check.resolve_patch_pair(args.game)
    layers = []
    if args.enabled == '1':
        # shadPS4's loose overlay convention, beside the original game.
        seen_legacy = set()
        for root_cand in (base_game, args.game):
            if root_cand.exists():
                legacy = Path(str(root_cand.resolve()) + '-mods')
                if legacy.is_dir() and legacy not in seen_legacy:
                    seen_legacy.add(legacy)
                    layers.append((legacy.name, legacy))
        # A directly selected loose overlay is also accepted (still honoring mods.json disabled, refs #57).
        if child(args.mods_dir, 'dvdroot_ps4').is_dir():
            disabled = set()
            if args.config and Path(args.config).is_file():
                settings = json.loads(Path(args.config).read_text(encoding='utf-8'))
                disabled_names = settings.get('disabled', [])
                if isinstance(disabled_names, list):
                    disabled = {n for n in disabled_names if isinstance(n, str)}
            if args.mods_dir.name not in disabled:
                layers.append((args.mods_dir.name, args.mods_dir))
        else:
            for name in selected(args.mods_dir, args.config):
                layers.append((name, args.mods_dir / name))
    if args.saves and args.state:
        backup_saves(args.saves, args.state, [name for name, _ in layers])
    extra_dirs = list(args.extra_mod)
    env_extra = os.environ.get('BB_COOP_EVENTS_DIR', '').strip()
    if env_extra:
        extra_dirs.append(Path(env_extra))
    for extra in extra_dirs:
        if extra.is_dir() and content_root(extra):
            layers.append((extra.name, extra))
    print(build_overlay(base_game, args.out, layers, patch=patch_game))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, TypeError) as error:
        print(f'Mods: {error}', file=sys.stderr)
        sys.exit(1)
