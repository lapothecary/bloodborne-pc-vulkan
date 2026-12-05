#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Cross-platform helper for Yharnam Together Seamless Co-op setup:
  - prepares patched boss .emevd.dcx events from the player's local game files (cached)
  - stages writable server data dir (<user>/coop_server_data) with default 0.0.0.0 shadnet.cfg
  - writes <user>/host_overrides.json redirecting PS4 game server to http://<host>:20443
  - ensures default coop_nickname / coop_password in bbport.ini on first launch
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import sys

GAME_SERVER = 'https://ss4.scej-network.jp:20443'
BACKEND_PORT = 20443
WEBAPI_PORT = 31315
LINK_PORT = 31314

ROOT = Path(__file__).resolve().parent.parent


def _file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(65536), b''):
            h.update(chunk)
    return h.hexdigest()


def _find_boss_patcher() -> Path:
    for cand in (ROOT / 'tools' / 'party_boss_events.py', ROOT / 'scripts' / 'party_boss_events.py'):
        if cand.is_file():
            return cand
    raise FileNotFoundError('tools/party_boss_events.py not found')


def prepare_events(game_dir: Path, user_dir: Path, patch_game_dir: Path | None = None) -> Path:
    game_dir = game_dir.resolve()
    events_src = game_dir / 'dvdroot_ps4' / 'event'
    sources: list[Path] = []
    if events_src.is_dir():
        sources.append(events_src)
    if patch_game_dir is not None:
        patch_events = patch_game_dir.resolve() / 'dvdroot_ps4' / 'event'
        if patch_events.is_dir() and patch_events != events_src:
            sources.append(patch_events)
    if not any((s / 'common.emevd.dcx').is_file() for s in sources):
        raise FileNotFoundError(f'Missing common.emevd.dcx in {events_src}')

    patcher = _find_boss_patcher()
    patcher_hash = _file_sha256(patcher)
    out_root = user_dir.resolve() / 'coop_events'
    out_events = out_root / 'dvdroot_ps4' / 'event'
    stamp_file = out_root / '.stamp.json'

    want_stamp = {
        'patcher_sha256': patcher_hash,
        'sources': [str(s) for s in sources],
    }
    if stamp_file.is_file() and (out_events / 'manifest.json').is_file():
        try:
            if json.loads(stamp_file.read_text(encoding='utf-8')) == want_stamp:
                return out_root
        except (OSError, ValueError):
            pass

    if out_root.exists():
        shutil.rmtree(out_root)
    out_events.mkdir(parents=True, exist_ok=True)

    if getattr(sys, 'frozen', False):
        cmd = [sys.executable, '--run-script', str(patcher), str(out_events), *(str(s) for s in sources)]
    else:
        cmd = [sys.executable, str(patcher), str(out_events), *(str(s) for s in sources)]
    no_win = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
    res = subprocess.run(cmd, capture_output=True, text=True, creationflags=no_win)
    if res.returncode != 0 or not (out_events / 'manifest.json').is_file():
        raise RuntimeError(f'party_boss_events.py failed ({res.returncode}): {res.stderr.strip()}')

    stamp_file.write_text(json.dumps(want_stamp, indent=2) + '\n', encoding='utf-8')
    return out_root


def write_overrides(host_ip: str, user_dir: Path) -> Path:
    host = (host_ip or '127.0.0.1').strip()
    if '://' in host:
        host = host.split('://', 1)[1]
    if ':' in host and not host.startswith('['):
        host = host.split(':', 1)[0]
    if not host:
        host = '127.0.0.1'
    user_dir = user_dir.resolve()
    user_dir.mkdir(parents=True, exist_ok=True)
    path = user_dir / 'host_overrides.json'
    payload = {GAME_SERVER: f'http://{host}:{BACKEND_PORT}'}
    path.write_text(json.dumps(payload, indent=2) + '\n', encoding='utf-8')
    return path


def stage_server_data(server_dir: Path, user_dir: Path) -> Path:
    data_dir = user_dir.resolve() / 'coop_server_data'
    data_dir.mkdir(parents=True, exist_ok=True)
    for fn in ('worlds.cfg', 'scoreboards.cfg'):
        src = server_dir / fn
        dst = data_dir / fn
        if src.is_file() and not dst.is_file():
            shutil.copy2(src, dst)
    for sub in ('data', 'backend'):
        src_d = server_dir / sub
        dst_d = data_dir / sub
        if src_d.is_dir():
            shutil.copytree(src_d, dst_d, dirs_exist_ok=True)
    cfg = data_dir / 'shadnet.cfg'
    if not cfg.is_file():
        src_cfg = server_dir / 'shadnet.cfg'
        if src_cfg.is_file():
            shutil.copy2(src_cfg, cfg)
        else:
            cfg.write_text(
                '[General]\n'
                'Host=0.0.0.0\n'
                'UnsecuredPort=31313\n'
                'MatchingUdpPort=31314\n'
                'WebApiPort=31315\n'
                'StatsPort=31320\n'
                'BloodborneBackend=true\n'
                'BloodborneSeamlessCoop=true\n'
                'CheckServerBuild=false\n'
                'TcpLocalOnly=false\n'
                'MakeAccountsAtSignIn=true\n'
                'BackendPort=20443\n'
                'BackendFolder=./backend\n'
                'Hosted=false\n',
                encoding='utf-8',
            )
    return data_dir


def _read_ini(path: Path) -> tuple[list[str], dict[str, str]]:
    if not path.is_file():
        return [], {}
    lines = path.read_text(encoding='utf-8', errors='replace').splitlines()
    vals: dict[str, str] = {}
    for line in lines:
        s = line.strip()
        if not s or s.startswith('#') or '=' not in s:
            continue
        k, v = s.split('=', 1)
        vals[k.strip()] = v.strip()
    return lines, vals


def _write_ini_updates(path: Path, updates: dict[str, str]) -> None:
    lines, _ = _read_ini(path)
    remaining = dict(updates)
    out = []
    for line in lines:
        s = line.strip()
        if s and not s.startswith('#') and '=' in s:
            k = s.split('=', 1)[0].strip()
            if k in remaining:
                out.append(f'{k}={remaining.pop(k)}')
                continue
        out.append(line)
    for k, v in remaining.items():
        out.append(f'{k}={v}')
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(out) + '\n', encoding='utf-8')


def ensure_identity(config_path: Path) -> dict[str, str]:
    _, vals = _read_ini(config_path)
    updates: dict[str, str] = {}
    mode = vals.get('coop_mode', 'host').strip().lower()
    if mode not in ('host', 'join'):
        mode = 'host'
    ip = vals.get('coop_server_ip', '127.0.0.1').strip() or '127.0.0.1'
    nick = vals.get('coop_nickname', '').strip()
    if not nick:
        nick = 'Hunter_' + secrets.token_hex(2).upper()
        updates['coop_nickname'] = nick
    pw = vals.get('coop_password', '').strip()
    if not pw:
        pw = secrets.token_urlsafe(12)
        updates['coop_password'] = pw
    no_glow = vals.get('coop_no_phantom_glow', '1').strip()
    if updates:
        _write_ini_updates(config_path, updates)
    target_host = '127.0.0.1' if mode == 'host' else ip
    if '://' in target_host:
        target_host = target_host.split('://', 1)[1]
    if ':' in target_host and not target_host.startswith('['):
        target_host = target_host.split(':', 1)[0]
    return {
        'mode': mode,
        'host': target_host or '127.0.0.1',
        'nick': nick,
        'password': pw,
        'no_glow': '1' if no_glow != '0' else '0',
    }


def detect_lan_ip() -> str:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(('8.8.8.8', 80))
            return s.getsockname()[0]
    except OSError:
        return '127.0.0.1'


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest='cmd', required=True)

    p_ev = sub.add_parser('prepare-events')
    p_ev.add_argument('--game', required=True, type=Path)
    p_ev.add_argument('--user', required=True, type=Path)
    p_ev.add_argument('--patch-game', default=None, type=Path)

    p_ov = sub.add_parser('write-overrides')
    p_ov.add_argument('--host', required=True)
    p_ov.add_argument('--user', required=True, type=Path)

    p_st = sub.add_parser('stage-server')
    p_st.add_argument('--server-dir', required=True, type=Path)
    p_st.add_argument('--user', required=True, type=Path)

    p_id = sub.add_parser('ensure-identity')
    p_id.add_argument('--config', required=True, type=Path)

    sub.add_parser('lan-ip')

    args = ap.parse_args()
    if args.cmd == 'prepare-events':
        print(prepare_events(args.game, args.user, args.patch_game))
    elif args.cmd == 'write-overrides':
        print(write_overrides(args.host, args.user))
    elif args.cmd == 'stage-server':
        print(stage_server_data(args.server_dir, args.user))
    elif args.cmd == 'ensure-identity':
        info = ensure_identity(args.config)
        print(f"{info['mode']}\t{info['host']}\t{info['nick']}\t{info['password']}\t{info['no_glow']}")
    elif args.cmd == 'lan-ip':
        print(detect_lan_ip())
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f'Co-op setup error: {exc}', file=sys.stderr)
        raise SystemExit(1)
