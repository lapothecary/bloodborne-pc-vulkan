#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Single-process fast pre-launch pipeline for run.sh.

Consolidates coop_setup, mods, check_boot_cache, content_profile, scaled-resolution &
patches.bin compilation, cached GPU device detection, and co-op identity/override setup
into one Python invocation instead of 7-8 sequential interpreter startups + a Vulkan probe.
"""
import argparse
import glob
import hashlib
import json
import os
from pathlib import Path
import shlex
import socket
import subprocess
import sys
import types

SCRIPTS_DIR = Path(__file__).resolve().parent
ROOT_DIR = SCRIPTS_DIR.parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import check_boot_cache
import content_profile
import game_check
import mods as mods_mod
import patches as patches_mod


def _gpu_hw_fingerprint() -> str:
    """Cheap PCI DRM + Vulkan ICD fingerprint (~0.2 ms) to cache bb-gpu-capabilities --device."""
    items: list[str] = []
    for card in sorted(glob.glob('/sys/class/drm/card*/device')):
        vals = []
        for field in ('vendor', 'device', 'subsystem_vendor', 'subsystem_device'):
            p = Path(card) / field
            try:
                vals.append(p.read_text(encoding='utf-8').strip())
            except OSError:
                vals.append('')
        items.append(f'{card}:' + ','.join(vals))
    nv_ver = Path('/proc/driver/nvidia/version')
    try:
        items.append('nv:' + nv_ver.read_text(encoding='utf-8').splitlines()[0].strip())
    except (OSError, IndexError):
        pass
    for icd_dir in ('/usr/share/vulkan/icd.d', '/etc/vulkan/icd.d', '/run/opengl-driver/share/vulkan/icd.d'):
        p = Path(icd_dir)
        if p.is_dir():
            for f in sorted(p.glob('*.json')):
                try:
                    st = f.stat()
                    items.append(f'icd:{f}:{st.st_size}:{st.st_mtime_ns}')
                except OSError:
                    pass
    items.append('vk_env:' + os.environ.get('VK_DRIVER_FILES', '') + '|' + os.environ.get('VK_ICD_FILENAMES', ''))
    return hashlib.sha256('\n'.join(items).encode('utf-8')).hexdigest()


def _detect_gpu_cached(out_dir: Path, caps_bin: Path) -> tuple[str, str]:
    cache_path = out_dir / '.gpu_device_cache.json'
    fp = _gpu_hw_fingerprint()
    if cache_path.is_file():
        try:
            data = json.loads(cache_path.read_text(encoding='utf-8'))
            if data.get('v') == 1 and data.get('fp') == fp and data.get('name'):
                return str(data.get('vendor', '')), str(data.get('name', ''))
        except (OSError, ValueError):
            pass
    if not (caps_bin.is_file() and os.access(caps_bin, os.X_OK)):
        return '', ''
    try:
        res = subprocess.run([str(caps_bin), '--device'], stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, text=True, check=False)
        line = res.stdout.strip()
        if '\t' in line:
            vendor, name = line.split('\t', 1)
        else:
            vendor, name = '', line
    except OSError:
        return '', ''
    if name:
        try:
            cache_path.write_text(json.dumps({'v': 1, 'fp': fp, 'vendor': vendor, 'name': name}) + '\n',
                                  encoding='utf-8')
        except OSError:
            pass
    return vendor, name


def _tcp_port_open(host: str, port: int, timeout: float = 0.05) -> bool:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except OSError:
        return False


def _resolve_mods_overlay(game: Path, out: Path, mods_dir: Path, mods_config: Path | None,
                          enabled: str, coop_events_dir: str) -> Path:
    mods_mod.cleanup_stale_overlays(out)
    base_game, patch_game = game_check.resolve_patch_pair(game)
    layers: list[tuple[str, Path]] = []
    if enabled == '1':
        seen_legacy = set()
        for root_cand in (base_game, game):
            if root_cand.exists():
                legacy = Path(str(root_cand.resolve()) + '-mods')
                if legacy.is_dir() and legacy not in seen_legacy:
                    seen_legacy.add(legacy)
                    layers.append((legacy.name, legacy))
        if mods_mod.child(mods_dir, 'dvdroot_ps4').is_dir():
            disabled: set[str] = set()
            if mods_config and mods_config.is_file():
                try:
                    cfg = json.loads(mods_config.read_text(encoding='utf-8'))
                    if isinstance(cfg.get('disabled'), list):
                        disabled = {n for n in cfg['disabled'] if isinstance(n, str)}
                except (OSError, ValueError):
                    pass
            if mods_dir.name not in disabled:
                layers.append((mods_dir.name, mods_dir))
        else:
            for name in mods_mod.selected(mods_dir, mods_config):
                layers.append((name, mods_dir / name))
    if coop_events_dir:
        extra = Path(coop_events_dir)
        if extra.is_dir() and mods_mod.content_root(extra):
            layers.append((extra.name, extra))
    return mods_mod.build_overlay(base_game, out, layers, patch=patch_game)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--game', required=True, type=Path)
    ap.add_argument('--data', required=True, type=Path)
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--config', required=True, type=Path)
    ap.add_argument('--user', required=True, type=Path)
    ap.add_argument('--caps', required=True, type=Path)
    ap.add_argument('--shell-env', required=True, type=Path)
    args = ap.parse_args()

    env = os.environ
    shell_vars: dict[str, str] = {}
    shell_unsets: list[str] = []

    def set_export(k: str, v: str) -> None:
        env[k] = v
        shell_vars[k] = v

    def unset_var(k: str) -> None:
        env.pop(k, None)
        shell_vars.pop(k, None)
        shell_unsets.append(k)

    # 0. Auto-detect & integrate genuine user-dumped DLC (e.g. Old Hunters SPEXPANSIONDLC03)
    #    for non-GOTY editions into <user>/addcont/<TITLE_ID>/<LABEL> (refs #53).
    ini_settings = patches_mod.read_settings(args.config)
    dlc_dir = env.get('BB_DLC_DIR') or ini_settings.get('dlc_dir', '')
    game_check.sync_addcont(args.game, args.user, extra_dirs=[dlc_dir] if dlc_dir else ())

    # 1. Co-op patched boss events (yharnam_together)
    coop_events_dir = ''
    is_yharnam = env.get('BB_ONLINE') == '1' and env.get('BB_NET_BACKEND') == 'yharnam_together'
    coop_setup_mod = None
    if is_yharnam and (SCRIPTS_DIR / 'coop_setup.py').is_file():
        import coop_setup as coop_setup_mod
        try:
            coop_events_dir = str(coop_setup_mod.prepare_events(args.game, args.user))
            set_export('BB_COOP_EVENTS_DIR', coop_events_dir)
        except Exception as err:
            print(f'Co-op: prepare-events skipped ({err})', file=sys.stderr)
            unset_var('BB_COOP_EVENTS_DIR')
    else:
        unset_var('BB_COOP_EVENTS_DIR')

    # 2. Mods + Co-op events overlay (supports optional external shared mods_dir in bbport.ini, refs #57)
    mods_dir_cfg = env.get('BB_MODS_DIR') or ini_settings.get('mods_dir', '')
    if mods_dir_cfg and Path(mods_dir_cfg).is_dir():
        mods_dir = Path(mods_dir_cfg)
        set_export('BB_MODS_DIR', str(mods_dir))
    else:
        mods_dir = args.data / 'mods'
    mods_cfg_str = env.get('BB_MODS_CONFIG') or str(args.data / 'mods.json')
    mods_cfg = Path(mods_cfg_str) if mods_cfg_str else None
    mods_enabled = env.get('BB_MODS_ENABLED', '1')
    resolved_game = _resolve_mods_overlay(args.game, args.out, mods_dir, mods_cfg,
                                          mods_enabled, coop_events_dir)
    orig_resolved = args.game.resolve()
    shell_vars['_PREP_GAME'] = str(resolved_game)
    if resolved_game != orig_resolved and resolved_game.name.startswith('mod-game-'):
        shell_vars['_PREP_MOD_GAME'] = str(resolved_game)
    else:
        shell_vars['_PREP_MOD_GAME'] = ''

    # 3. Boot image cache check (prepare / link_libc / link_modules only on miss)
    if check_boot_cache.is_cache_valid(resolved_game, args.out):
        home = os.path.expanduser('~')
        out_disp = str(args.out)
        if home and out_disp.startswith(home):
            out_disp = '~' + out_disp[len(home):]
        print(f'[bb_vulkan] Boot image cache hit: {out_disp}/boot-linked.bin (skipped prepare/link)')
    else:
        for script_name in ('prepare.py', 'link_libc.py', 'link_modules.py'):
            subprocess.run([sys.executable, str(SCRIPTS_DIR / script_name),
                            str(resolved_game), '--out', str(args.out)], check=True)
        check_boot_cache.write_stamp(resolved_game, args.out)

    # 4. Content profile (cached via stamp)
    content_profile.prepare(resolved_game, args.out, env.get('BB_CONTENT_SKU', 'full'))

    # 5. Resolution / live-res / patches.bin (cached via stamp)
    if env.get('BB_AUTO_RENDER_RES') == '1':
        for k in ('BB_RENDER_RES', 'BB_OUTPUT_RES', 'BB_AUTO_RENDER_RES'):
            unset_var(k)

    fps = env.get('BB_FPS') or 'uncap'
    settings = patches_mod.read_settings(args.config)
    out_res_cfg = settings.get('output_res', 'auto').strip().lower()
    if (out_res_cfg == 'auto' and not env.get('BB_MONITOR_SIZE') and
            args.caps.is_file() and os.access(args.caps, os.X_OK)):
        try:
            disp_out = subprocess.run([str(args.caps), '--displays'], stdout=subprocess.PIPE,
                                      stderr=subprocess.DEVNULL, text=True, check=False).stdout
        except OSError:
            disp_out = ''
        wanted = env.get('BB_DISPLAY', '')
        first_mon = ''
        chosen_mon = ''
        idx = 0
        for row in disp_out.splitlines():
            parts = row.split('\t')
            if len(parts) < 2 or not parts[1]:
                continue
            idx += 1
            dname, dsize = parts[0], parts[1]
            dprim = parts[2] if len(parts) > 2 else '0'
            if not first_mon:
                first_mon = dsize
            if wanted:
                if wanted == dname or wanted == str(idx):
                    chosen_mon = dsize
                    break
            elif dprim == '1':
                chosen_mon = dsize
                break
        if not chosen_mon and first_mon:
            chosen_mon = first_mon
        if chosen_mon:
            set_export('BB_MONITOR_SIZE', chosen_mon)
            print(f"Output: the monitor's resolution, {chosen_mon} (output_res=auto)")

    scaled_render = ''
    scaled_output = ''
    if not env.get('BB_RENDER_RES'):
        sizes = patches_mod.scaled_sizes(settings, 2)
        if sizes:
            scaled_render = f'{sizes[0][0]}x{sizes[0][1]}'
            scaled_output = f'{sizes[1][0]}x{sizes[1][1]}'

    live = '0'
    if scaled_output:
        live = env.get('BB_LIVE_RES', '')
        if not live:
            live = settings.get('live_resolution', '0').strip()
        if live == 'auto' and args.caps.is_file() and os.access(args.caps, os.X_OK):
            try:
                res = subprocess.run([str(args.caps), '--live-resolution'], stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, check=False)
                for err_line in res.stderr.splitlines():
                    if 'MANGOHUD' not in err_line:
                        print(err_line, file=sys.stderr)
                live = res.stdout.strip() or '0'
            except OSError:
                live = '0'
        live = '1' if live == '1' else '0'

    if live == '1':
        print(f'Output {scaled_output}: live resolution changes (live_resolution=0: startup patch)')
    elif scaled_output:
        set_export('BB_RENDER_RES', scaled_render)
        set_export('BB_OUTPUT_RES', scaled_output)
        set_export('BB_AUTO_RENDER_RES', '1')
        dmem = env.get('BB_DMEM_MB') or '9152'
        set_export('BB_DMEM_MB', dmem)
        print(f'Output {scaled_output}: scene {scaled_render}, direct memory {dmem} MiB (live_resolution=1: live changes)')

    patch_ns = types.SimpleNamespace(
        patches_dir=Path(env.get('BB_PATCHES_DIR') or (args.data / 'patches')),
        patches_config=Path(env.get('BB_PATCHES_CONFIG') or (args.data / 'patches.json')),
        xml=ROOT_DIR / 'patches' / 'Bloodborne.xml',
        fps=fps,
        extra=env.get('BB_PATCHES', ''),
        app_version='01.09',
        out=args.out,
        settings=args.config,
        game_dir=resolved_game,
        render_res=env.get('BB_RENDER_RES', ''),
        output_res=env.get('BB_OUTPUT_RES', ''),
        large_heaps=env.get('BB_LARGE_HEAPS', '0') if env.get('BB_LARGE_HEAPS') in ('0', '1') else '0',
        print_scaled=False,
        print_preset_size=False,
        align=2,
    )
    patches_mod.compile_from_args(patch_ns)

    # 6. Cached GPU device detection (avoids ~83 ms Vulkan init every launch)
    gpu_vendor = ''
    gpu_name = ''
    if (not env.get('BB_PC_MODEL')) or (env.get('BB_AUTO_NOHIZ', '1') != '0' and not env.get('RADV_DEBUG')):
        gpu_vendor, gpu_name = _detect_gpu_cached(args.out, args.caps)
    shell_vars['_PREP_GPU_VENDOR'] = gpu_vendor
    shell_vars['_PREP_GPU_NAME'] = gpu_name

    # 7. Yharnam Together identity + local server check + host_overrides.json (in-process)
    if is_yharnam and coop_setup_mod is not None:
        info = coop_setup_mod.ensure_identity(args.config)
        shell_vars['_PREP_COOP_MODE'] = info['mode']
        shell_vars['_PREP_COOP_HOST'] = info['host']
        shell_vars['_PREP_COOP_NICK'] = info['nick']
        shell_vars['_PREP_COOP_PASS'] = info['password']
        shell_vars['_PREP_COOP_NOGLOW'] = info['no_glow']

        srv_bin = None
        for cand in (ROOT_DIR / 'out' / 'server' / 'bb-coop-server',
                     ROOT_DIR / 'bin' / 'server' / 'bb-coop-server',
                     ROOT_DIR / 'server' / 'bb-coop-server'):
            if cand.is_file() and os.access(cand, os.X_OK):
                srv_bin = cand
                break
        shell_vars['_PREP_SRV_BIN'] = str(srv_bin) if srv_bin else ''

        port_web = _tcp_port_open('127.0.0.1', 31315)
        port_be = _tcp_port_open('127.0.0.1', 20443) if port_web else False
        if port_web and port_be:
            shell_vars['_PREP_LOCAL_SRV_READY'] = '1'
            shell_vars['_PREP_SRV_DATA'] = ''
            ov_path = coop_setup_mod.write_overrides('127.0.0.1', args.user)
            shell_vars['_PREP_OVERRIDES_JSON'] = str(ov_path)
        else:
            shell_vars['_PREP_LOCAL_SRV_READY'] = '0'
            if srv_bin is not None:
                srv_data = coop_setup_mod.stage_server_data(srv_bin.parent, args.user)
                shell_vars['_PREP_SRV_DATA'] = str(srv_data)
                # Pre-write 127.0.0.1 overrides for the local server run.sh is about to start.
                ov_path = coop_setup_mod.write_overrides('127.0.0.1', args.user)
                shell_vars['_PREP_OVERRIDES_JSON'] = str(ov_path)
            else:
                shell_vars['_PREP_SRV_DATA'] = ''
                ov_path = coop_setup_mod.write_overrides(info['host'], args.user)
                shell_vars['_PREP_OVERRIDES_JSON'] = str(ov_path)

    # Emit compact bash script for run.sh to source
    lines = []
    for k in shell_unsets:
        lines.append(f'unset {k}')
    for k, v in shell_vars.items():
        if k.startswith('_PREP_'):
            lines.append(f'{k}={shlex.quote(v)}')
        else:
            lines.append(f'export {k}={shlex.quote(v)}')
    args.shell_env.parent.mkdir(parents=True, exist_ok=True)
    args.shell_env.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    return 0


if __name__ == '__main__':
    sys.exit(main())
