# SPDX-FileCopyrightText: Copyright 2026 bbport contributors
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepare explicit offline AppContent metadata; SKU is a probe setting, not a license check."""
import argparse
import hashlib
import json
import os
import struct
from pathlib import Path
from prepare import sfo
import game_check


def _stamp_sig(sfo_path: Path, sku: str) -> str:
    resolved = sfo_path.resolve()
    st = resolved.stat()
    payload = json.dumps({'v': 1, 'sku': sku, 'sfo': [str(resolved), st.st_size, st.st_mtime_ns]},
                         sort_keys=True, separators=(',', ':')).encode('utf-8')
    return hashlib.sha256(payload).hexdigest()


def prepare(game, out, sku='full'):
    sfo_path = game_check.game_file(game, 'sce_sys/param.sfo')
    stamp_path = out / '.content_profile.stamp.json'
    content_bin = out / 'content.bin'
    content_json = out / 'content-profile.json'
    sig = _stamp_sig(sfo_path, sku)
    if (os.environ.get('BB_FORCE_PREPARE', '') != '1' and stamp_path.is_file() and
            content_bin.is_file() and content_bin.stat().st_size > 0 and content_json.is_file()):
        try:
            if json.loads(stamp_path.read_text(encoding='utf-8')).get('sig') == sig:
                print(f'AppContent profile: SKU={sku} (cached)')
                return
        except (OSError, ValueError):
            pass
    values=sfo(sfo_path.read_bytes())
    params=[values.get(f'USER_DEFINED_PARAM_{i}',0) for i in range(1,5)]
    if any(type(v) is not int or not 0<=v<=0xffffffff for v in params):
        raise ValueError('invalid user-defined parameter')
    profile=dict(title_id=values.get('TITLE_ID'),sku=sku,sku_source='explicit probe setting',
                 user_params=params, mounted_addons=[],boot_attr=0)
    out.mkdir(parents=True,exist_ok=True)
    content_bin.write_bytes(struct.pack('<8s5I',b'BBCONT01',{'full':3,'trial':1}[sku],*params))
    content_json.write_text(json.dumps(profile,indent=2)+'\n', encoding='utf-8')
    stamp_path.write_text(json.dumps({'v': 1, 'sig': sig}) + '\n', encoding='utf-8')
    print(f'AppContent profile: SKU={sku} (probe setting), user params={params}, mounted add-ons=0')

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('game',type=Path)
    p.add_argument('--out',type=Path,default=Path(__file__).resolve().parent.parent/'out')
    p.add_argument('--sku',choices=['full','trial'],default='full')
    a=p.parse_args();prepare(a.game,a.out,a.sku)
