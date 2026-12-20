#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 bbport contributors
# SPDX-License-Identifier: GPL-2.0-or-later
"""The game files bbport runs: Bloodborne with the 1.09 update merged in. The retail releases (the
US CUSA00900, the European Game of the Year edition CUSA03173, the Asian The Old Hunters Edition
CUSA03023, ...) share the same 1.09 executable.

Other versions start and then fail inside the game's code (the base game 1.00 faults at guest
offset 0x20348b8): hooks and patches use the addresses of this one executable. The check compares
the loaded executable image, whose hash is the same whatever tool dumped it (the SELF headers
around it differ). The shaders must also unpack: an extraction tool that leaves
parts of compressed sectors stale (LibOrbisPkg PkgTool on .NET 6 or newer, issue #81) makes the
game hang while it loads them, with no error. BB_SKIP_GAME_CHECK=1 skips both.

Run as a script, it checks every .dcx file of a game folder: game_check.py GAME_DIR
(game_check.py --texture-pack GAME_DIR [CACHE]: whether the folder holds a texture pack, for run.sh)
"""
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import zlib
from pathlib import Path

# The retail releases (the list of content IDs from PR #117): Bloodborne, then the editions with
# The Old Hunters. The executable decides in the end: SUPPORTED_IMAGE.
BASE_TITLES = ('CUSA00900', 'CUSA00207', 'CUSA00208', 'CUSA00299', 'CUSA01363')  # US EU UK JP AS
GOTY_TITLES = ('CUSA03179', 'CUSA03173', 'CUSA03014', 'CUSA03023')  # US EU JP AS (Old Hunters built-in)
SUPPORTED_TITLES = BASE_TITLES + GOTY_TITLES
OLD_HUNTERS_LABEL = 'SPEXPANSIONDLC03'
SUPPORTED_VERSION = '01.09'
SUPPORTED_IMAGE = '071df19c8880086d97182dbc057bc8cb37badaca57d9112683836b24a0444c0a'
# The 1.09 executable with Lance McDonald's 60 fps patch applied to it, as some dumps ship it
# (seen on US CUSA00900): one of its edits inverts a branch in the menu code (+0xf6d90d) and the
# gestures menu crashes the game. bbport has its own 60 fps; the clean 1.09 eboot.bin is needed.
LANCE_60FPS_IMAGE = 'bbc91f4dff6bc3118b039464289e39878a8fdfc802a07fab9d5fe84d935a676f'
# The game loads these first; a broken extraction damages most files, these among them.
CHECKED_FOLDER = 'dvdroot_ps4/shader'
PATCH_SUFFIXES = ('-patch', '_patch', '.patch', '-update', '_update', '.update', '-patch0109', '-1.09')
DLC_SUFFIXES = ('-dlc', '_dlc', '.dlc', '-addcont', '_addcont', '-addon', '_addon',
                '-oldhunters', '-old-hunters', '_old_hunters')
_CUSA_RE = re.compile(r'(CUSA\d{5})', re.IGNORECASE)
_LABEL_RE = re.compile(r'^[A-Za-z0-9_-]{1,16}$')


def _unwrap_game_root(folder):
    """Unwrap a single wrapper directory (app0, a retail TITLE_ID, or game) if eboot.bin is inside it."""
    folder = Path(folder)
    try:
        if not folder.is_dir():
            return folder
        if (folder / 'eboot.bin').is_file() or (folder / 'sce_sys/param.sfo').is_file():
            return folder
        entries = [e for e in folder.iterdir() if e.is_dir() and not e.name.startswith('.')]
        for sub in ('app0', 'uroot', *SUPPORTED_TITLES, 'game'):
            for entry in entries:
                if entry.name.casefold() == sub.casefold():
                    if (entry / 'eboot.bin').is_file() or (entry / 'sce_sys/param.sfo').is_file():
                        return entry
        if len(entries) == 1 and ((entries[0] / 'eboot.bin').is_file() or (entries[0] / 'sce_sys/param.sfo').is_file()):
            return entries[0]
    except OSError:
        pass
    return folder


def _sfo_info(folder):
    from prepare import sfo
    try:
        return sfo((Path(folder) / 'sce_sys/param.sfo').read_bytes())
    except (OSError, ValueError, IndexError):
        return {}


def _has_libc(folder):
    return (Path(folder) / 'sce_module/libc.prx').is_file()


def _strip_patch_suffix(name):
    lower = name.casefold()
    for suffix in PATCH_SUFFIXES:
        if lower.endswith(suffix) and len(name) > len(suffix):
            return name[:-len(suffix)]
    return None


def resolve_patch_pair(game):
    """Return `(base_dir, patch_dir)` for a game directory.

    Supports shadPS4-style split folders (`CUSA03173` + `CUSA03173-patch`) whether the user selects
    the base folder (`CUSA03173`), the update folder (`CUSA03173-patch`), or their parent folder.
    If the game is already in a single folder (or no companion folder exists), returns `(folder, None)`.
    """
    raw = Path(game)
    folder = _unwrap_game_root(raw)
    info = _sfo_info(folder)
    title = info.get('TITLE_ID', '')
    version = info.get('APP_VER', '')
    has_libc = _has_libc(folder)
    outer = raw if raw != folder and _strip_patch_suffix(raw.name) else folder
    base_stem = _strip_patch_suffix(outer.name)
    search_parents = []
    for p in (outer.parent, folder.parent, raw):
        try:
            if p.is_dir() and p not in search_parents:
                search_parents.append(p)
        except OSError:
            pass

    # Case 1: User selected the patch folder (missing sce_module/libc.prx, or named *-patch / *-update).
    if not has_libc or base_stem is not None:
        wanted_names = [n.casefold() for n in (base_stem, title) if n]
        for parent in search_parents:
            try:
                entries = list(parent.iterdir())
            except OSError:
                continue
            for entry in entries:
                if not entry.is_dir() or entry == outer or entry == folder:
                    continue
                cand = _unwrap_game_root(entry)
                if cand == folder or not _has_libc(cand):
                    continue
                if entry.name.casefold() in wanted_names or (title and _sfo_info(cand).get('TITLE_ID') == title):
                    return cand, folder
            for entry in entries:
                if not entry.is_dir() or entry == outer or entry == folder:
                    continue
                cand = _unwrap_game_root(entry)
                if cand != folder and _has_libc(cand) and _sfo_info(cand).get('TITLE_ID') in SUPPORTED_TITLES:
                    return cand, folder

    # Case 2: User selected the base folder (e.g. CUSA03173 v01.00); look for a sibling *-patch folder.
    patch_names = {
        f'{name.casefold()}{suf}'
        for name in (outer.name, folder.name, title) if name
        for suf in PATCH_SUFFIXES
    }
    for parent in search_parents:
        try:
            entries = list(parent.iterdir())
        except OSError:
            continue
        for entry in entries:
            if not entry.is_dir() or entry == outer or entry == folder:
                continue
            cand = _unwrap_game_root(entry)
            if cand == folder or not (cand / 'eboot.bin').is_file():
                continue
            cand_info = _sfo_info(cand)
            is_named_patch = entry.name.casefold() in patch_names or _strip_patch_suffix(entry.name) is not None
            same_title = not title or not cand_info.get('TITLE_ID') or cand_info.get('TITLE_ID') == title
            if is_named_patch and same_title:
                if cand_info.get('APP_VER') == SUPPORTED_VERSION or version != SUPPORTED_VERSION:
                    return folder, cand

    return folder, None


def game_file(game, relative):
    """Path to `relative` in the patch folder if present there, else in the base game folder."""
    base, patch = resolve_patch_pair(game)
    if patch is not None:
        cand = patch / relative
        if cand.exists():
            return cand
    return base / relative


def game_title_id(game):
    """Return the game's TITLE_ID (e.g. 'CUSA00900', 'CUSA03173') from param.sfo or folder name."""
    base, patch = resolve_patch_pair(game)
    for cand in (patch, base, Path(game)):
        if cand is None:
            continue
        tid = _sfo_info(cand).get('TITLE_ID', '')
        if tid:
            return str(tid).upper()
    for cand in (base, Path(game)):
        m = _CUSA_RE.search(cand.name)
        if m:
            return m.group(1).upper()
    return ''


def _valid_entitlement_label(label):
    return bool(label and _LABEL_RE.match(label))


def _inspect_addcont_dir(folder, expected_title=''):
    """If `folder` is a genuine PS4 add-on dump (param.sfo CATEGORY=ac or SPEXPANSIONDLC03),
    return `(title_id, entitlement_label, resolved_folder)`, else None."""
    folder = Path(folder)
    try:
        if not folder.is_dir() or (folder / 'eboot.bin').is_file():
            return None
    except OSError:
        return None

    expected_u = expected_title.upper() if expected_title else ''

    # 1. Strongest signal: genuine PS4 add-on param.sfo with CATEGORY=ac
    info = _sfo_info(folder)
    if str(info.get('CATEGORY', '')).casefold() == 'ac':
        tid = str(info.get('TITLE_ID', '')).upper()
        if not tid:
            m = _CUSA_RE.search(str(info.get('CONTENT_ID', '')) + ' ' + folder.name)
            tid = m.group(1).upper() if m else expected_u
        if expected_u and tid and tid != expected_u:
            return None
        if not tid or tid not in SUPPORTED_TITLES:
            return None
        content_id = str(info.get('CONTENT_ID', ''))
        label = content_id.rsplit('-', 1)[-1] if '-' in content_id else ''
        if not _valid_entitlement_label(label) and _valid_entitlement_label(folder.name):
            label = folder.name
        if _valid_entitlement_label(label):
            return tid, label, folder

    # 2. Well-known Old Hunters entitlement folder naming (e.g. SPEXPANSIONDLC03 or
    #    UP9000-CUSA00900_00-SPEXPANSIONDLC03) from shadPS4 / PKG extraction dumps.
    low = folder.name.casefold()
    oh_low = OLD_HUNTERS_LABEL.casefold()
    if low == oh_low or low.endswith('-' + oh_low) or low.endswith('_' + oh_low):
        m = _CUSA_RE.search(folder.name)
        name_tid = m.group(1).upper() if m else ''
        if not name_tid:
            pm = _CUSA_RE.search(folder.parent.name)
            name_tid = pm.group(1).upper() if pm else ''
        if expected_u and name_tid and name_tid != expected_u:
            return None
        tid = name_tid or expected_u
        if tid in SUPPORTED_TITLES:
            return tid, OLD_HUNTERS_LABEL, folder

    return None


def _scan_addcont_container(container, expected_title, found):
    """Inspect a container folder (e.g. addcont/, dlc/, CUSA00900-dlc/, or user-picked DLC dir)
    without recursing deeply into game data trees."""
    container = Path(container)
    try:
        if not container.is_dir() or (container / 'eboot.bin').is_file():
            return
    except OSError:
        return

    direct = _inspect_addcont_dir(container, expected_title)
    if direct is not None:
        tid, label, src = direct
        found.setdefault((tid, label), src)
        return

    # Check common nested layouts: <container>/addcont/<title>/*, <container>/<title>/*, <container>/*
    subdirs_to_check = [container]
    for sub_name in ('addcont', 'dlc', 'user/addcont'):
        sub = container / sub_name
        if sub.is_dir():
            subdirs_to_check.append(sub)

    for root in subdirs_to_check:
        try:
            entries = sorted(root.iterdir(), key=lambda p: p.name.casefold())
        except OSError:
            continue
        for entry in entries:
            if not entry.is_dir() or entry.name.startswith('.') or (entry / 'eboot.bin').is_file():
                continue
            hit = _inspect_addcont_dir(entry, expected_title)
            if hit is not None:
                tid, label, src = hit
                found.setdefault((tid, label), src)
                continue
            # One extra level for <TITLE_ID>/<LABEL> (shadPS4 addcont/<TITLE_ID>/SPEXPANSIONDLC03)
            ent_u = entry.name.upper()
            if (expected_title and ent_u == expected_title.upper()) or ent_u in SUPPORTED_TITLES:
                try:
                    sub_entries = sorted(entry.iterdir(), key=lambda p: p.name.casefold())
                except OSError:
                    continue
                for sub_e in sub_entries:
                    if not sub_e.is_dir() or sub_e.name.startswith('.'):
                        continue
                    sub_hit = _inspect_addcont_dir(sub_e, expected_title)
                    if sub_hit is not None:
                        tid, label, src = sub_hit
                        found.setdefault((tid, label), src)


def discover_addcont(game, extra_dirs=()):
    """Discover genuine user-dumped PS4 add-on (DLC) folders associated with `game`.

    Checks (strictly non-fabricating — returns [] when no DLC dump exists):
      1. Explicit `extra_dirs` (e.g. BB_DLC_DIR / dlc_dir from bbport.ini).
      2. Sibling folders next to the game / patch folder (e.g. CUSA00900-dlc, SPEXPANSIONDLC03,
         UP9000-CUSA00900_00-SPEXPANSIONDLC03, addcont/CUSA00900/SPEXPANSIONDLC03, or any sibling
         containing a PS4 add-on param.sfo with CATEGORY=ac and matching TITLE_ID).
      3. Standard shadPS4 parent layouts (e.g. <root>/games/CUSA00900 + <root>/user/addcont/CUSA00900/...).

    Returns a list of `(title_id, entitlement_label, source_path)`.
    """
    raw = Path(game)
    base, patch = resolve_patch_pair(raw)
    title = game_title_id(raw)
    if title in GOTY_TITLES and not extra_dirs:
        return []

    found = {}
    for extra in extra_dirs or ():
        if extra:
            _scan_addcont_container(Path(extra), title, found)

    outer = raw if raw != base and _strip_patch_suffix(raw.name) else base
    direct_parents = []
    for p in (outer.parent, base.parent, raw, base, patch):
        if p is None:
            continue
        try:
            if p.is_dir() and p not in direct_parents:
                direct_parents.append(p)
        except OSError:
            pass

    skip_dirs = {p.resolve() for p in (raw, base, patch, outer) if p is not None and p.exists()}
    title_low = title.casefold() if title else ''

    for parent in direct_parents:
        for container_name in ('addcont', 'dlc', 'addons', 'user/addcont'):
            c = parent / container_name
            if c.is_dir():
                _scan_addcont_container(c, title, found)
        try:
            entries = sorted(parent.iterdir(), key=lambda p: p.name.casefold())
        except OSError:
            continue
        for entry in entries:
            if not entry.is_dir() or entry.name.startswith('.'):
                continue
            try:
                if entry.resolve() in skip_dirs:
                    continue
            except OSError:
                continue
            if (entry / 'eboot.bin').is_file():
                continue
            hit = _inspect_addcont_dir(entry, title)
            if hit is not None:
                tid, label, src = hit
                found.setdefault((tid, label), src)
                continue
            low = entry.name.casefold()
            is_dlc_named = (
                low in ('addcont', 'dlc', 'addons')
                or any(low.endswith(suf) for suf in DLC_SUFFIXES)
                or 'old hunter' in low or 'old_hunter' in low or 'old-hunter' in low
                or (title_low and (low.startswith(title_low + '-') or low.startswith(title_low + '_'))
                    and _strip_patch_suffix(entry.name) is None)
            )
            if is_dlc_named:
                _scan_addcont_container(entry, title, found)

    # shadPS4 layout: <shadps4_root>/games/CUSA00900 paired with <shadps4_root>/user/addcont/CUSA00900/...
    grandparent = outer.parent.parent if outer.parent != outer.parent.parent else None
    if grandparent is not None and grandparent not in direct_parents:
        for container_name in ('addcont', 'user/addcont', 'dlc'):
            c = grandparent / container_name
            if c.is_dir():
                _scan_addcont_container(c, title, found)

    return [(tid, label, src) for (tid, label), src in sorted(found.items())]


def sync_addcont(game, user_dir, extra_dirs=(), log_fn=None):
    """Auto-integrate discovered genuine DLC folders into `<user_dir>/addcont/<TITLE_ID>/<LABEL>`.

    Idempotent: never overwrites existing user addcont files and never creates entitlements
    unless a real DLC folder was discovered (or already exists under `<user_dir>/addcont`).
    Returns a list of active `(title_id, label, target_dir)` tuples.
    """
    user_dir = Path(user_dir)
    addcont_root = user_dir / 'addcont'
    active = {}

    # Preserve already-installed user add-ons
    if addcont_root.is_dir():
        try:
            for tid_dir in sorted(addcont_root.iterdir()):
                if not tid_dir.is_dir() or tid_dir.name.startswith('.'):
                    continue
                for lbl_dir in sorted(tid_dir.iterdir()):
                    if lbl_dir.is_dir() and not lbl_dir.name.startswith('.') and _valid_entitlement_label(lbl_dir.name):
                        active[(tid_dir.name.upper(), lbl_dir.name)] = lbl_dir
        except OSError:
            pass

    discovered = discover_addcont(game, extra_dirs=extra_dirs)
    max_copy_bytes = 64 * 1024 * 1024
    for tid, label, src in discovered:
        dst = addcont_root / tid / label
        try:
            same = dst.exists() and dst.resolve() == src.resolve()
        except OSError:
            same = False
        if same:
            active[(tid, label)] = dst
            continue
        already_existed = dst.is_dir()
        try:
            dst.mkdir(parents=True, exist_ok=True)
            for root, _dirs, files in os.walk(src):
                rel_root = Path(root).relative_to(src)
                target_sub = dst / rel_root
                target_sub.mkdir(parents=True, exist_ok=True)
                for fname in files:
                    sf = Path(root) / fname
                    df = target_sub / fname
                    if df.exists() or sf.is_symlink():
                        continue
                    try:
                        if sf.stat().st_size <= max_copy_bytes:
                            shutil.copy2(sf, df)
                    except OSError:
                        pass
            if not already_existed:
                msg = f'DLC: auto-detected {tid}/{label} from {src} -> {dst}'
                if log_fn:
                    log_fn(msg)
                else:
                    print(msg)
            active[(tid, label)] = dst
        except OSError as err:
            msg = f'DLC: failed to register {tid}/{label} from {src}: {err}'
            if log_fn:
                log_fn(msg)
            else:
                print(msg, file=sys.stderr)

    return [(tid, label, path) for (tid, label), path in sorted(active.items())]


def image_sha256(game):
    """The SHA-256 of eboot.bin's loaded image (its loadable segments at their addresses)."""
    from prepare import parse_self, span  # same directory
    elf, header, ph, _segments, _missing = parse_self(game_file(game, 'eboot.bin').read_bytes())
    loads = [p for p in ph if p['type'] in (1, 0x61000010)]
    image = bytearray(max(p['vaddr'] + p['memsz'] for p in loads))
    for p in loads:
        image[p['vaddr']:p['vaddr'] + p['filesz']] = span(elf, p['offset'], p['filesz'])
    return hashlib.sha256(image).hexdigest()


def dcx_broken(path):
    """True when a DFLT .dcx file does not unpack to its stated size or fails zlib's checksum.
    Other compressions are not checked."""
    data = Path(path).read_bytes()
    if data[:4] != b'DCX\0' or data[0x18:0x1C] != b'DCS\0' or data[0x28:0x2C] != b'DFLT':
        return False
    size, packed = struct.unpack_from('>II', data, 0x1C)
    try:
        return len(zlib.decompress(data[0x4C:0x4C + packed])) != size
    except zlib.error:
        return True


def broken_files(game, folder=CHECKED_FOLDER):
    """The .dcx files under the game's folder that do not unpack (paths relative to the game)."""
    base, patch = resolve_patch_pair(game)
    seen = {}
    for root in (base, patch) if patch else (base,):
        for f in sorted((root / folder).rglob('*.dcx')):
            seen[str(f.relative_to(root))] = f
    return [rel for rel, f in sorted(seen.items()) if dcx_broken(f)]


# Texture packs (#240): upscaled map textures, baked into the game folder or merged from the mods
# folder, fill the game's graphics heaps where the retail game fits. The game's own GPU allocations
# then fail: textures flicker, and the effects of the Forbidden Woods (loaded behind Iosefka's
# Clinic) got a missing buffer and crashed the game (139). run.sh gives such a folder the larger
# heaps of the resolution patches above 1080p. The retail 1.09 maps' textures are at most 4096
# pixels on a side; the pack of #240 has 8192x2048 ones.
RETAIL_TEXTURE_SIDE = 4096
# Only archive entries this large are opened: a texture with a side above 4096 packs to more (in
# the pack of #240, 4.2 MiB and up; 8192x256 BC1 with mips is 1.4 MiB unpacked). One entry in
# twelve of the retail maps.
TEXTURE_PACK_MIN_ENTRY = 256 << 10


def texture_files(game):
    """The map texture archives (.tpfbhd, read with their .tpfbdt) and loose .tpf.dcx files.
    Directory links are followed: mods.py's merged view links the folders no mod changes."""
    found = []
    for folder, _dirs, names in os.walk(Path(game) / 'dvdroot_ps4/map', followlinks=True):
        for name in names:
            if name.casefold().endswith(('.tpfbhd', '.tpf.dcx')):
                found.append(Path(folder) / name)
    return sorted(found)


def tpf_side(blob):
    """The larger side of the first texture in a DFLT .dcx PS4 TPF, 0 for anything else."""
    if blob[:4] != b'DCX\0' or blob[0x28:0x2C] != b'DFLT':
        return 0
    try:
        tpf = zlib.decompressobj().decompress(blob[0x4C:], 32)
    except zlib.error:
        return 0
    # TPF header (16 bytes, platform 4: PS4), then the first texture: offset, size, format, type,
    # mipmaps, flags, width, height.
    if tpf[:4] != b'TPF\0' or len(tpf) < 32 or tpf[12] != 4:
        return 0
    return max(struct.unpack_from('<HH', tpf, 28))


def archive_side(bhd_path):
    """The larger side of the first oversized texture in a .tpfbhd/.tpfbdt pair, else 0."""
    bdt_path = next((p for p in bhd_path.parent.iterdir() if p.name.casefold() ==
                     bhd_path.name[:-3].casefold() + 'bdt'), None)
    bhd = bhd_path.read_bytes()
    # BHF4 with the game's 36-byte entries: flags, -1, packed size, unpacked size, offset, id, name.
    if bdt_path is None or bhd[:4] != b'BHF4' or struct.unpack_from('<q', bhd, 0x20)[0] != 36:
        return 0
    count = struct.unpack_from('<i', bhd, 0x0C)[0]
    with open(bdt_path, 'rb') as bdt:
        for i in range(count):
            packed, = struct.unpack_from('<q', bhd, 0x40 + 36 * i + 8)
            offset, = struct.unpack_from('<I', bhd, 0x40 + 36 * i + 24)
            if packed < TEXTURE_PACK_MIN_ENTRY:
                continue
            bdt.seek(offset)
            side = tpf_side(bdt.read(0x4C + 512))
            if side > RETAIL_TEXTURE_SIDE:
                return side
    return 0


def find_texture_pack(game, files):
    """(file, side) for the first of `files` with a texture larger than the retail game's."""
    for path in files:
        try:
            if path.name.casefold().endswith('.tpfbhd'):
                side = archive_side(path)
            elif path.stat().st_size >= TEXTURE_PACK_MIN_ENTRY:
                with open(path, 'rb') as f:
                    side = tpf_side(f.read(0x4C + 512))
            else:
                side = 0
        except (OSError, struct.error, IndexError):
            continue
        if side > RETAIL_TEXTURE_SIDE:
            return str(path.relative_to(game)), side
    return None


def texture_pack(game, cache=None):
    """(file, side): a map texture of the game folder larger than the retail game's (its file,
    relative to the game, and its larger side), or None. `cache`: a JSON file that keeps the
    answer until a texture file's size or time changes (the first look reads ~8600 entries)."""
    game = Path(game)
    files = texture_files(game)
    stats = []
    for path in files:
        try:
            st = path.stat()
        except OSError:
            continue
        stats.append((str(path.relative_to(game)), st.st_size, st.st_mtime_ns))
    key = hashlib.sha256(repr(stats).encode()).hexdigest()
    if cache:
        try:
            saved = json.loads(Path(cache).read_text(encoding='utf-8'))
            if saved.get('key') == key:
                return tuple(saved['found']) if saved.get('found') else None
        except (OSError, ValueError, TypeError, KeyError):
            pass
        print(f'Texture check: looking for a texture pack in the map textures (once, kept in '
              f'{Path(cache).name})', file=sys.stderr)
    found = find_texture_pack(game, files)
    if cache:
        try:
            Path(cache).write_text(json.dumps({'key': key, 'found': found}), encoding='utf-8')
        except OSError:
            pass
    return found


def problem(game, image_hash=None):
    """None for the supported game, else (kind, title, version): kind is 'missing_update' (base
    game or an older update), 'wrong_eboot' (param.sfo says 1.09, eboot.bin is another version),
    'patched_eboot' (the 1.09 eboot.bin with a 60 fps patch baked in), 'other_title' (another
    edition), 'unreadable' or 'damaged_files' (the right game, but its shaders do not unpack: a
    broken extraction)."""
    if os.environ.get('BB_SKIP_GAME_CHECK') == '1':
        return None
    from prepare import sfo
    try:
        info = sfo(game_file(game, 'sce_sys/param.sfo').read_bytes())
    except (OSError, ValueError, IndexError):
        info = {}
    title, version = info.get('TITLE_ID', '?'), info.get('APP_VER', '?')
    try:
        image_hash = image_hash or image_sha256(game)
        if image_hash == SUPPORTED_IMAGE:
            return ('damaged_files', title, version) if broken_files(game) else None
    except (OSError, ValueError, IndexError, StopIteration, KeyError):
        return 'unreadable', title, version
    if image_hash == LANCE_60FPS_IMAGE:
        return 'patched_eboot', title, version
    if title not in SUPPORTED_TITLES:
        return 'other_title', title, version
    if version != SUPPORTED_VERSION:
        return 'missing_update', title, version
    return 'wrong_eboot', title, version


def explain(kind, title, version):
    """What is wrong and what to do, for the log (English)."""
    found = f'Found {title} version {version} (sce_sys/param.sfo).'
    return {
        'missing_update': f'{found} bbport needs the 1.09 update: place the dumped 1.09 update '
                          f'folder (e.g. {title}-patch) next to the game folder, or copy its '
                          'files into the game folder.',
        'wrong_eboot': f'{found} param.sfo is from 1.09 but eboot.bin is not: copy eboot.bin from '
                       'the dumped 1.09 update into the game folder, replacing the old one.',
        'patched_eboot': f'{found} This eboot.bin has the 60 fps patch by Lance McDonald applied '
                         'to it, which crashes the game when the gestures menu opens (bbport has its '
                         'own 60 fps): copy eboot.bin from a clean dump of the 1.09 update into the '
                         'game folder, replacing this one.',
        'other_title': f'{found} This is not a retail release of Bloodborne: bbport runs Bloodborne '
                       '(any region, The Old Hunters editions too) with update 1.09.',
        'unreadable': f'{found} eboot.bin could not be read as a decrypted PS4 executable: dump '
                      'the game and the 1.09 update again.',
        'damaged_files': f'{found} The game files are damaged: the shaders in {CHECKED_FOLDER} do '
                         'not unpack, and the game would hang while loading them. The extraction '
                         'tool left parts of compressed sectors stale (LibOrbisPkg PkgTool on '
                         '.NET 6 or newer, issue #81): extract the game and the 1.09 update again '
                         'with a fixed tool. scripts/game_check.py GAME_DIR checks every file.',
        'missing_base': f'{found} This folder is only the 1.09 update patch (sce_module/libc.prx is '
                        f'missing): place the base game folder (e.g. {title}) next to this patch '
                        'folder, or select the base game folder.',
    }[kind]


def main(argv):
    """game_check.py GAME_DIR: every .dcx file of the game, those that do not unpack listed.
    game_check.py --texture-pack GAME_DIR [CACHE]: "1 <what was found>" for a texture pack, else "0"."""
    if len(argv) in (3, 4) and argv[1] == '--texture-pack':
        found = texture_pack(argv[2], argv[3] if len(argv) == 4 else None)
        print(f'1 a texture pack: {found[0]} has {found[1]}-pixel textures, the retail game '
              f'{RETAIL_TEXTURE_SIDE} at most' if found else '0')
        return 0
    if len(argv) != 2:
        print('Usage: game_check.py GAME_DIR | --texture-pack GAME_DIR [CACHE]', file=sys.stderr)
        return 2
    game = Path(argv[1])
    files = sorted((game / 'dvdroot_ps4').rglob('*.dcx'))
    broken = []
    for number, path in enumerate(files, 1):
        if dcx_broken(path):
            broken.append(path)
            print(f'damaged: {path.relative_to(game)}')
        if number % 1000 == 0:
            print(f'{number} of {len(files)} checked', file=sys.stderr)
    print(f'{len(broken)} of {len(files)} .dcx files do not unpack')
    return 1 if broken else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
