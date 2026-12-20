#!/usr/bin/env python3
"""
A/B & Multi-Effect GPU Dump Comparator for Bloodborne PC Vulkan.

Compares any two (or more) timestamped `logs/gpu_profile_dump_*.txt` dumps captured
via the Insert menu ("Dump ALL GPU Passes & Draws") in the same scene so you can
measure the exact ms, watts, draw calls, triangle/index count, and per-shader cost
of any individual graphics effect (Dynamic Shadows, XeGTAO, SSR, SSGI, PostFX, etc.).

Usage:
  python3 tools/compare_gpu_dumps.py                  # Auto-compare the 2 newest dumps
  python3 tools/compare_gpu_dumps.py --list           # List all saved dumps with settings & totals
  python3 tools/compare_gpu_dumps.py A.txt B.txt      # Detailed A vs B diff
  python3 tools/compare_gpu_dumps.py --matrix A B C   # Side-by-side table for multiple dumps
"""

from __future__ import annotations

import argparse
import glob
import os
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Tuple

DEFAULT_LOGS_DIR = Path("/mnt/SSD2/Bloodborne_Vulkan_Project/bb_vulkan/logs")


@dataclass
class PassEntry:
    ms: float
    pct: float
    watts: float
    seg_per_f: float
    desc: str


@dataclass
class DrawPairEntry:
    draws_per_f: float
    idx_per_f: float
    res: str
    mrts: int
    vs: str
    ps: str
    tag: str

    @property
    def key(self) -> str:
        return f"{self.res} [{self.mrts} MRT] vs {self.vs[-8:]} ps {self.ps[-8:]} [{self.tag}]"


@dataclass
class DumpData:
    path: Path
    timestamp: str = ""
    location: str = ""
    settings_raw: str = ""
    settings_kv: Dict[str, str] = field(default_factory=dict)
    frames: int = 0
    active_ms: float = 0.0
    idle_ms: float = 0.0
    total_ms: float = 0.0
    board_w: float = 0.0
    active_w: float = 0.0
    header_draws_f: float = 0.0
    header_idx_f: float = 0.0
    passes: Dict[str, PassEntry] = field(default_factory=dict)
    draw_pairs: Dict[str, DrawPairEntry] = field(default_factory=dict)


def parse_settings_tokens(line: str) -> Dict[str, str]:
    kv: Dict[str, str] = {}
    m_res = re.search(r"Active Settings:\s*(\d+x\d+\s*->\s*\d+x\d+)", line)
    if m_res:
        kv["Res"] = m_res.group(1)
    m_up = re.search(r"Up:\s*([^|]+)", line)
    if m_up:
        kv["Up"] = m_up.group(1).strip()
    m_pfx = re.search(r"PostFX:\s*([^|]+)", line)
    if m_pfx:
        kv["PostFX"] = m_pfx.group(1).strip()
    for m in re.finditer(r"\b(AO|DynSh|SSR|SSGI|PCSS|HDR|TQ|SQ|AF|Cloth|DoF|MB|Bloom|Haze|CA)=([^\s)|]+)", line):
        kv[m.group(1)] = m.group(2)
    return kv


def classify_category(desc: str) -> str:
    d = desc
    if "NativeSSR" in d or "ssr_hiz" in d or "ssr_" in d:
        return "5. SSR"
    if "XeGTAO" in d or "BilateralBlurCompute" in d or "ssao_" in d:
        return "3. SSAO / XeGTAO"
    if "NativePostFX" in d or "glow_blur" in d or "bloom_" in d or "8c08444c" in d or "ps_8650418f" in d:
        return "8. PostFX / Bloom / Tonemap"
    if "R16G16Sfloat" in d or "vsm_" in d or "1ae03d75" in d or "12483d6d" in d or "0f61fd27" in d:
        return "1b. Local Shadow VSM"
    if "4096x4096" in d or "6144x6144" in d or "8192x8192" in d or "csm_" in d or "shadow_pack" in d or "f55643de" in d or "a0e88f56" in d:
        return "1a. Sun Shadow CSM"
    if "gbuf" in d or "R8G8B8A8Srgb" in d:
        return "2. G-Buffer (World+Foliage)"
    if "B10G11R11UfloatPack32" in d or "_pbr" in d or "_ibr" in d or "atmos_fog" in d or "light_vol" in d or "fog_vol" in d:
        return "4. Deferred PBR & Sky/Fog"
    if "vfx_" in d or "_mist" in d or "fwd_pbr" in d or "motblur" in d or "_half" in d or "sss_blur" in d:
        return "6. Forward Alpha / VFX / Vel"
    if "dispatch" in d or "copy" in d or "clear" in d or "submission start" in d:
        return "7. Compute / Copies / Barriers"
    if "scaleform" in d or "RCAS" in d or "UI" in d:
        return "10. UI / Present"
    return "9. Other / Misc"


def parse_dump(path: Path) -> DumpData:
    dd = DumpData(path=path)
    section = 0
    re_pass = re.compile(
        r"^\s*([0-9.]+)\s*\|\s*(IDLE|[0-9.]+%)\s*\|\s*([0-9.]+)\s*\|\s*([0-9.]+)\s*\|\s*(.+?)\s*$"
    )
    re_draw = re.compile(
        r"^\s*([0-9.]+)\s+draws/f\s+([0-9.]+)\s+idx/f\s+(\d+x\d+)\s+\[(\d+)\s+MRT\]\s+vs\s+([0-9a-fA-F]+)\s+ps\s+([0-9a-fA-F]+)\s+\[(.+?)\]\s*$"
    )
    with open(path, "r", errors="replace") as f:
        for raw in f:
            ln = raw.rstrip("\n")
            if ln.startswith("Timestamp:"):
                m = re.match(r"Timestamp:\s*([^|]+)\|\s*Location:\s*(.+)", ln)
                if m:
                    dd.timestamp = m.group(1).strip()
                    dd.location = m.group(2).strip()
                continue
            if ln.startswith("Active Settings:"):
                dd.settings_raw = ln
                dd.settings_kv = parse_settings_tokens(ln)
                continue
            if ln.startswith("Frames:"):
                m = re.search(r"Frames:\s*(\d+)", ln)
                if m:
                    dd.frames = int(m.group(1))
                m_d = re.search(r"Draws/f:\s*([0-9.]+)", ln)
                if m_d:
                    dd.header_draws_f = float(m_d.group(1))
                m_i = re.search(r"Indices/f:\s*([0-9.]+)", ln)
                if m_i:
                    dd.header_idx_f = float(m_i.group(1))
                continue
            if ln.startswith("Active GPU Work:"):
                m = re.search(
                    r"Active GPU Work:\s*([0-9.]+)\s*ms/frame\s*\|\s*Idle/Cap Wait:\s*([0-9.]+)\s*ms/frame\s*\|\s*Total Window:\s*([0-9.]+)",
                    ln,
                )
                if m:
                    dd.active_ms = float(m.group(1))
                    dd.idle_ms = float(m.group(2))
                    dd.total_ms = float(m.group(3))
                continue
            if ln.startswith("Live Board Power:"):
                m = re.search(r"Live Board Power:\s*([0-9.]+)\s*W\s*\(Est\. Active Power:\s*([0-9.]+)", ln)
                if m:
                    dd.board_w = float(m.group(1))
                    dd.active_w = float(m.group(2))
                continue
            if "--- [1] ALL GPU PASSES" in ln:
                section = 1
                continue
            if "--- [2] ALL UNIQUE SHADER PAIRS" in ln:
                section = 2
                continue
            if ln.startswith("--- ["):
                section = 0
                continue
            if section == 1:
                m = re_pass.match(ln)
                if m and m.group(2) != "IDLE":
                    desc = m.group(5).strip()
                    if "presenter, GPU idle" in desc or "(gap" in desc:
                        continue
                    ent = PassEntry(
                        ms=float(m.group(1)),
                        pct=float(m.group(2).rstrip("%")),
                        watts=float(m.group(3)),
                        seg_per_f=float(m.group(4)),
                        desc=desc,
                    )
                    if desc in dd.passes:
                        prev = dd.passes[desc]
                        prev.ms += ent.ms
                        prev.pct += ent.pct
                        prev.watts += ent.watts
                        prev.seg_per_f += ent.seg_per_f
                    else:
                        dd.passes[desc] = ent
            elif section == 2:
                m = re_draw.match(ln)
                if m:
                    dp = DrawPairEntry(
                        draws_per_f=float(m.group(1)),
                        idx_per_f=float(m.group(2)),
                        res=m.group(3),
                        mrts=int(m.group(4)),
                        vs=m.group(5),
                        ps=m.group(6),
                        tag=m.group(7),
                    )
                    dd.draw_pairs[dp.key] = dp

    if dd.header_draws_f == 0.0 and dd.draw_pairs:
        dd.header_draws_f = sum(x.draws_per_f for x in dd.draw_pairs.values())
    if dd.header_idx_f == 0.0 and dd.draw_pairs:
        dd.header_idx_f = sum(x.idx_per_f for x in dd.draw_pairs.values())
    return dd


def find_dumps(logs_dir: Path) -> List[Path]:
    pats = [
        str(logs_dir / "gpu_profile_dump_*.txt"),
        str(logs_dir / "gpu_profile_dump.txt"),
    ]
    paths: List[Path] = []
    for p in pats:
        paths.extend(Path(x) for x in glob.glob(p))
    paths = sorted(set(paths), key=lambda p: p.stat().st_mtime)
    return paths


def fmt_delta(val: float, unit: str = "", prec: int = 3) -> str:
    sign = "+" if val >= 0 else ""
    return f"{sign}{val:.{prec}f}{unit}"


def list_dumps(paths: List[Path]) -> None:
    if not paths:
        print("No GPU profile dumps found.")
        return
    print(f"{'#':>2} | {'File':<35} | {'Active':>8} | {'Power':>6} | {'Draws':>7} | {'Key Settings / Location'}")
    print("-" * 125)
    for idx, p in enumerate(paths, 1):
        d = parse_dump(p)
        keys = []
        for k in ("DynSh", "AO", "SSR", "SSGI", "PCSS", "SQ", "CA"):
            if k in d.settings_kv:
                keys.append(f"{k}={d.settings_kv[k]}")
        meta = " ".join(keys) if keys else "(legacy dump without settings header)"
        if d.location:
            meta += f" | {d.location}"
        print(
            f"{idx:>2} | {p.name:<35} | {d.active_ms:>6.3f}ms | {d.board_w:>5.1f}W | "
            f"{d.header_draws_f:>7.1f} | {meta}"
        )


def compare_ab(a: DumpData, b: DumpData, top_n: int = 12) -> None:
    print("=" * 105)
    print(f"A (Baseline): {a.path.name}  [{a.timestamp or 'legacy'}]")
    print(f"B (Compare) : {b.path.name}  [{b.timestamp or 'legacy'}]")
    if a.location or b.location:
        print(f"Location A  : {a.location}")
        print(f"Location B  : {b.location}")
        if a.location and b.location and a.location != b.location:
            print("  [!] NOTE: Position or camera angle differed slightly between A and B.")
    # Settings diff
    all_keys = sorted(set(a.settings_kv.keys()) | set(b.settings_kv.keys()))
    diffs = []
    for k in all_keys:
        va = a.settings_kv.get(k, "?")
        vb = b.settings_kv.get(k, "?")
        if va != vb:
            diffs.append(f"{k}: {va} -> {vb}")
    if diffs:
        print("Settings Diff: " + " | ".join(diffs))
    elif a.settings_kv or b.settings_kv:
        print("Settings Diff: (identical settings)")
    print("=" * 105)

    # Headline totals
    d_ms = b.active_ms - a.active_ms
    pct_ms = (d_ms / a.active_ms * 100.0) if a.active_ms > 1e-6 else 0.0
    d_w = b.board_w - a.board_w
    d_drw = b.header_draws_f - a.header_draws_f
    d_idx = b.header_idx_f - a.header_idx_f
    print(
        f"Active GPU : {a.active_ms:6.3f} ms -> {b.active_ms:6.3f} ms  "
        f"({fmt_delta(d_ms, ' ms')}, {fmt_delta(pct_ms, '%', 1)})"
    )
    print(f"Board Power: {a.board_w:6.1f} W  -> {b.board_w:6.1f} W   ({fmt_delta(d_w, ' W', 1)})")
    print(
        f"Draws/frame: {a.header_draws_f:6.1f}    -> {b.header_draws_f:6.1f}     "
        f"({fmt_delta(d_drw, '', 1)})"
    )
    print(
        f"Indices/f  : {a.header_idx_f / 1e6:6.2f} M  -> {b.header_idx_f / 1e6:6.2f} M   "
        f"({fmt_delta(d_idx / 1e6, ' M', 2)} = {fmt_delta(d_idx / 3e6, ' M tris', 2)})"
    )

    # Category breakdown
    cats_a: Dict[str, float] = {}
    cats_b: Dict[str, float] = {}
    for desc, ent in a.passes.items():
        c = classify_category(desc)
        cats_a[c] = cats_a.get(c, 0.0) + ent.ms
    for desc, ent in b.passes.items():
        c = classify_category(desc)
        cats_b[c] = cats_b.get(c, 0.0) + ent.ms
    print("\n--- [1] CATEGORY BREAKDOWN (ms/frame) ---")
    print(f"  {'Category':<30} | {'A (ms)':>8} | {'B (ms)':>8} | {'Delta':>10}")
    print("  " + "-" * 66)
    for c in sorted(set(cats_a.keys()) | set(cats_b.keys())):
        va = cats_a.get(c, 0.0)
        vb = cats_b.get(c, 0.0)
        print(f"  {c:<30} | {va:8.4f} | {vb:8.4f} | {fmt_delta(vb - va, ' ms', 4):>10}")

    # Per-pass ms deltas
    all_descs = set(a.passes.keys()) | set(b.passes.keys())
    pass_deltas: List[Tuple[float, float, float, str, str]] = []
    for desc in all_descs:
        va = a.passes[desc].ms if desc in a.passes else 0.0
        vb = b.passes[desc].ms if desc in b.passes else 0.0
        tag = "[NEW] " if desc not in a.passes else ("[GONE]" if desc not in b.passes else "      ")
        pass_deltas.append((vb - va, va, vb, tag, desc))

    pass_deltas.sort(key=lambda x: abs(x[0]), reverse=True)
    print(f"\n--- [2] TOP {top_n} GPU TIME CHANGES (B - A, ms/frame) ---")
    print(f"  {'Delta':>10} | {'A ms':>7} | {'B ms':>7} | {'Flag':<6} | Description")
    print("  " + "-" * 98)
    for delta, va, vb, tag, desc in pass_deltas[:top_n]:
        if abs(delta) < 0.002:
            break
        print(f"  {fmt_delta(delta, 'ms', 4):>10} | {va:7.4f} | {vb:7.4f} | {tag:<6} | {desc}")

    # Per-shader draw & triangle deltas
    all_keys = set(a.draw_pairs.keys()) | set(b.draw_pairs.keys())
    draw_deltas: List[Tuple[float, float, float, float, float, str, str]] = []
    for k in all_keys:
        da = a.draw_pairs.get(k)
        db = b.draw_pairs.get(k)
        d0, i0 = (da.draws_per_f, da.idx_per_f) if da else (0.0, 0.0)
        d1, i1 = (db.draws_per_f, db.idx_per_f) if db else (0.0, 0.0)
        tag = "[NEW] " if da is None else ("[GONE]" if db is None else "      ")
        draw_deltas.append((d1 - d0, i1 - i0, d0, d1, i1 / 1e6 - i0 / 1e6, tag, k))

    draw_deltas.sort(key=lambda x: (abs(x[0]) * 10000.0 + abs(x[1])), reverse=True)
    print(f"\n--- [3] TOP {top_n} DRAW / GEOMETRY CHANGES (B - A) ---")
    print(f"  {'dDraws':>8} | {'dIdx(M)':>8} | {'A drw':>6} | {'B drw':>6} | {'Flag':<6} | Shader Pair")
    print("  " + "-" * 98)
    for dd_v, di_v, d0, d1, dim, tag, k in draw_deltas[:top_n]:
        if abs(dd_v) < 0.5 and abs(di_v) < 5000:
            break
        print(f"  {fmt_delta(dd_v, '', 1):>8} | {fmt_delta(dim, 'M', 2):>8} | {d0:6.1f} | {d1:6.1f} | {tag:<6} | {k}")


def compare_matrix(dumps: List[DumpData]) -> None:
    base = dumps[0]
    print(f"=== MULTI-EFFECT MATRIX (Baseline = #1 {base.path.name}) ===")
    print(f"{'#':>2} | {'File':<32} | {'Active':>8} | {'Delta':>9} | {'Power':>6} | {'Draws':>7} | {'Idx(M)':>7} | Diff vs #1")
    print("-" * 125)
    for idx, d in enumerate(dumps, 1):
        diffs = []
        for k in sorted(set(base.settings_kv.keys()) | set(d.settings_kv.keys())):
            if base.settings_kv.get(k) != d.settings_kv.get(k):
                diffs.append(f"{k}={d.settings_kv.get(k, '?')}")
        diff_s = "(baseline)" if idx == 1 else (", ".join(diffs) if diffs else "(same settings)")
        print(
            f"{idx:>2} | {d.path.name:<32} | {d.active_ms:>6.3f}ms | "
            f"{fmt_delta(d.active_ms - base.active_ms, 'ms', 3):>9} | "
            f"{d.board_w:>5.1f}W | {d.header_draws_f:>7.1f} | {d.header_idx_f / 1e6:>6.2f}M | {diff_s}"
        )


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare Bloodborne PC Vulkan GPU profile dumps.")
    ap.add_argument("files", nargs="*", help="Dump files (default: compare 2 newest in logs/)")
    ap.add_argument("--logs-dir", type=Path, default=DEFAULT_LOGS_DIR)
    ap.add_argument("--list", action="store_true", help="List all saved dumps with settings and totals")
    ap.add_argument("--matrix", action="store_true", help="Show multi-dump comparison matrix")
    ap.add_argument("--top", type=int, default=12, help="Number of top pass/draw deltas to print")
    args = ap.parse_args()

    if args.list:
        list_dumps(find_dumps(args.logs_dir))
        return 0

    if args.files:
        paths = [Path(f) for f in args.files]
    else:
        all_dumps = find_dumps(args.logs_dir)
        if len(all_dumps) < 2:
            print(f"Need at least 2 dumps in {args.logs_dir} (found {len(all_dumps)}).")
            list_dumps(all_dumps)
            return 1
        paths = all_dumps[-2:]

    dumps = [parse_dump(p) for p in paths]
    if args.matrix or len(dumps) > 2:
        compare_matrix(dumps)
        if len(dumps) == 2:
            print()
            compare_ab(dumps[0], dumps[1], top_n=args.top)
    else:
        compare_ab(dumps[0], dumps[1], top_n=args.top)
    return 0


if __name__ == "__main__":
    sys.exit(main())
