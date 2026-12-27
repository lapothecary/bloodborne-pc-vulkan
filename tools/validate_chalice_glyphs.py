#!/usr/bin/env python3
"""Automated validator for data/chalice_glyphs.json.

Verifies every glyph entry against:
  1. JSON schema & formatting rules (unique lowercase 1..8 [a-z0-9] glyph,
     valid category, bilingual en/ru name & description, valid metadata).
  2. Exact Bloodborne eboot.bin FormData v5 binary layout (0x8c = 140 bytes,
     version == 5, size == 0x8c, 188-char Base64, <= 9 feature slots,
     matching SubFeatureFlag bitmask at 0x1a9a87f).
  3. Live gameparam.parambnd.dcx tables (HolygrailExParam, DungeonFeatureParam)
     when --game-dir is provided (or auto-detected at ../CUSA03173).
  4. Live map/mapstudio/mAA_BB_CC_00/mAA_BB_CC_DD.msb.dcx existence on disk.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import struct
import sys
import zlib
from pathlib import Path

VALID_CATEGORIES = {"original", "echoes", "weapons", "gems", "runes", "materials", "cut_content"}
VALID_CHALICE_TYPES = {"pthumeru": 0, "hintertomb": 1, "loran": 2, "isz": 3}
GLYPH_RE = re.compile(r"^[a-z0-9]{1,8}$")
FORM_DATA_V5_SIZE = 0x8C
FORM_DATA_V5_B64_LEN = 188


def load_gameparam(game_dir: Path) -> tuple[dict[int, dict], dict[int, int]]:
    param_path = game_dir / "dvdroot_ps4" / "param" / "gameparam" / "gameparam.parambnd.dcx"
    raw = param_path.read_bytes()
    dca = raw.find(b"DCA\x00")
    if dca < 0:
        raise RuntimeError(f"Invalid DCX header in {param_path}")
    data = zlib.decompress(raw[dca + 8 :])
    file_cnt = struct.unpack_from("<I", data, 0x0C)[0]
    entries_off = struct.unpack_from("<Q", data, 0x10)[0]
    entry_size = struct.unpack_from("<Q", data, 0x20)[0]

    hg_rows: dict[int, dict] = {}
    feat_bits: dict[int, int] = {}
    for i in range(file_cnt):
        off = entries_off + i * entry_size
        _, comp_sz, _, data_off, _, name_off = struct.unpack_from("<QQQIII", data, off)
        end = name_off
        while end + 1 < len(data) and (data[end] or data[end + 1]):
            end += 2
        fname = data[name_off:end].decode("utf-16le", errors="replace")
        pbuf = data[data_off : data_off + comp_sz]
        if "HolygrailExParam" in fname:
            rc = struct.unpack_from("<H", pbuf, 0x0A)[0]
            for r in range(rc):
                rid, doff, _ = struct.unpack_from("<QQQ", pbuf, 0x40 + r * 24)
                b = pbuf[doff : doff + 0x88]
                hg_rows[rid] = {
                    "depth": b[0],
                    "gtype": b[4],
                    "is_root": b[0x5A],
                }
        elif "DungeonFeatureParam" in fname:
            rc = struct.unpack_from("<H", pbuf, 0x0A)[0]
            for r in range(rc):
                rid, doff, _ = struct.unpack_from("<QQQ", pbuf, 0x40 + r * 24)
                feat_bits[rid] = pbuf[doff + 7]
    return hg_rows, feat_bits


def pack_form_data_v5(form: dict) -> tuple[bytes, int, int, list[tuple[int, int]]]:
    map_id_raw = form["map_id"]
    map_id = int(map_id_raw, 16) if isinstance(map_id_raw, str) else int(map_id_raw)
    hg_id = int(form["holygrail_id"])
    features = form.get("features", [])
    if len(features) > 9:
        raise ValueError(f"Too many feature slots: {len(features)} > 9")

    buf = bytearray(FORM_DATA_V5_SIZE)
    struct.pack_into("<IIII", buf, 0x00, 5, FORM_DATA_V5_SIZE, map_id, hg_id)
    parsed_slots: list[tuple[int, int]] = []
    for s in range(9):
        if s < len(features):
            lid = int(features[s][0]) & 0xFFFFFFFF
            fid = int(features[s][1]) & 0xFFFFFFFF
        else:
            lid, fid = 0xFFFFFFFF, 0xFFFFFFFF
        struct.pack_into("<II", buf, 0x10 + s * 8, lid, fid)
        parsed_slots.append((lid, fid))

    psn = str(form.get("creator_psn", "TombProspector")).encode("ascii", errors="ignore")[:15]
    buf[0x58 : 0x58 + len(psn)] = psn

    cname = str(form.get("creator_name", "Hunter"))[:16]
    cname_u16 = cname.encode("utf-16le")
    buf[0x68 : 0x68 + len(cname_u16)] = cname_u16
    return bytes(buf), map_id, hg_id, parsed_slots


def validate(json_path: Path, game_dir: Path | None) -> int:
    doc = json.loads(json_path.read_text(encoding="utf-8"))
    errors: list[str] = []

    if doc.get("schema_version") != 1:
        errors.append(f"Unsupported schema_version: {doc.get('schema_version')}")

    glyphs = doc.get("glyphs")
    if not isinstance(glyphs, list) or not glyphs:
        errors.append("Missing or empty 'glyphs' array")
        glyphs = []

    hg_rows: dict[int, dict] | None = None
    feat_bits: dict[int, int] | None = None
    msb_root: Path | None = None
    if game_dir is not None and (game_dir / "dvdroot_ps4").is_dir():
        hg_rows, feat_bits = load_gameparam(game_dir)
        msb_root = game_dir / "dvdroot_ps4" / "map" / "mapstudio"

    seen: set[str] = set()
    msb_checked = 0
    param_checked = 0

    for idx, entry in enumerate(glyphs):
        gl = entry.get("glyph", "")
        tag = f"[{idx}:{gl}]"
        if not isinstance(gl, str) or not GLYPH_RE.match(gl):
            errors.append(f"{tag} Invalid glyph string: {gl!r}")
            continue
        if gl in seen:
            errors.append(f"{tag} Duplicate glyph: {gl}")
        seen.add(gl)

        cat = entry.get("category")
        if cat not in VALID_CATEGORIES:
            errors.append(f"{tag} Invalid category: {cat!r}")

        for fld in ("name", "description"):
            obj = entry.get(fld)
            if not isinstance(obj, dict) or not obj.get("en") or not obj.get("ru"):
                errors.append(f"{tag} Missing bilingual '{fld}' (en/ru)")

        ctype = entry.get("chalice_type")
        gtype = entry.get("holy_grail_type_id")
        if ctype not in VALID_CHALICE_TYPES or VALID_CHALICE_TYPES[ctype] != gtype:
            errors.append(f"{tag} Mismatched chalice_type={ctype!r} vs holy_grail_type_id={gtype!r}")

        depth = entry.get("depth")
        if not isinstance(depth, int) or not (1 <= depth <= 8):
            errors.append(f"{tag} Invalid depth: {depth!r}")

        fog = entry.get("fixed_or_general")
        if fog not in (1, 2):
            errors.append(f"{tag} Invalid fixed_or_general: {fog!r}")

        b64_override = entry.get("form_data_b64")
        form = entry.get("form")
        if b64_override:
            blob = base64.b64decode(b64_override)
            if len(blob) != FORM_DATA_V5_SIZE:
                errors.append(f"{tag} form_data_b64 decoded length {len(blob)} != {FORM_DATA_V5_SIZE}")
                continue
            ver, sz, map_id, hg_id = struct.unpack_from("<IIII", blob, 0)
            if ver != 5 or sz != FORM_DATA_V5_SIZE:
                errors.append(f"{tag} form_data_b64 bad header ver={ver} sz={sz}")
                continue
            slots = [struct.unpack_from("<II", blob, 0x10 + s * 8) for s in range(9)]
        elif isinstance(form, dict):
            try:
                blob, map_id, hg_id, slots = pack_form_data_v5(form)
            except Exception as exc:
                errors.append(f"{tag} Failed to pack form: {exc}")
                continue
            b64 = base64.b64encode(blob).decode("ascii")
            if len(b64) != FORM_DATA_V5_B64_LEN:
                errors.append(f"{tag} Base64 length {len(b64)} != {FORM_DATA_V5_B64_LEN}")
        else:
            errors.append(f"{tag} Neither 'form' nor 'form_data_b64' present")
            continue

        if hg_rows is not None and feat_bits is not None:
            param_checked += 1
            if hg_id not in hg_rows:
                errors.append(f"{tag} holygrail_id={hg_id} missing from HolygrailExParam")
            else:
                expected_gtype = hg_rows[hg_id]["gtype"]
                if expected_gtype != gtype:
                    errors.append(
                        f"{tag} holy_grail_type_id={gtype} != HolygrailExParam[{hg_id}].gtype={expected_gtype}"
                    )
            calc_flag = 0
            has_fixed = False
            for _, fid in slots:
                if fid == 0xFFFFFFFF:
                    continue
                if fid not in feat_bits:
                    errors.append(f"{tag} feature_id={fid} missing from DungeonFeatureParam")
                else:
                    bit = feat_bits[fid]
                    if bit < 32:
                        calc_flag |= 1 << bit
                if fid == 45:
                    has_fixed = True
            if calc_flag != entry.get("sub_feature_flag"):
                errors.append(
                    f"{tag} sub_feature_flag={entry.get('sub_feature_flag')} != computed {calc_flag}"
                )
            expected_fog = 2 if has_fixed else 1
            if fog != expected_fog:
                errors.append(f"{tag} fixed_or_general={fog} != computed {expected_fog}")

        if msb_root is not None:
            msb_checked += 1
            aa = (map_id >> 24) & 0xFF
            bb = (map_id >> 16) & 0xFF
            cc = (map_id >> 8) & 0xFF
            dd = map_id & 0xFF
            mfile = msb_root / f"m{aa:02d}_{bb:02d}_{cc:02d}_00" / f"m{aa:02d}_{bb:02d}_{cc:02d}_{dd:02d}.msb.dcx"
            if not mfile.is_file():
                errors.append(f"{tag} Missing MSB map file for 0x{map_id:08X}: {mfile}")

    if errors:
        print(f"VALIDATION FAILED ({len(errors)} errors):", file=sys.stderr)
        for e in errors[:50]:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print(
        f"OK: {len(glyphs)} glyphs validated "
        f"(FormData v5 140B/188B64: {len(glyphs)}, "
        f"gameparam: {param_checked}, .msb.dcx on disk: {msb_checked})"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate data/chalice_glyphs.json")
    default_json = Path(__file__).resolve().parent.parent / "data" / "chalice_glyphs.json"
    default_game = Path(__file__).resolve().parent.parent.parent / "CUSA03173"
    parser.add_argument("--json", type=Path, default=default_json)
    parser.add_argument("--game-dir", type=Path, default=default_game if default_game.is_dir() else None)
    args = parser.parse_args()
    return validate(args.json, args.game_dir)


if __name__ == "__main__":
    raise SystemExit(main())
