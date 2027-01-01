#!/usr/bin/env python3
"""Autonomous invisible headless RT/PT visual + telemetry benchmark driver.

Launches Bloodborne PC Vulkan inside `gamescope --backend headless` (hardware RTX/RADV
Vulkan, zero desktop window, zero audio via BB_AUDIO=none), auto-loads the active save
into gameplay, optionally freezes world simulation (`world_freeze=1`) for pixel-exact
A/B comparisons, steps through RT/PT/DLSS-RR configurations live in a single run, and
captures BOTH lossless 2560x1440 PNG screenshots and 120-frame A/B telemetry snapshots
without touching `bbport.ini`.

Usage:
  python3 tools/headless_rt_bench.py --suite batch1_cal
  python3 tools/headless_rt_bench.py --suite rr_atrous --settle 3.0
  python3 tools/headless_rt_bench.py --suite vanilla_vs_pt --no-freeze
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import re
import signal
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

import numpy as np
from PIL import Image


REPO_ROOT = Path(__file__).resolve().parent.parent


@dataclass(frozen=True)
class BenchStep:
    name: str
    params: dict[str, str]
    settle_s: float = 2.8
    capture_ab: bool = True
    capture_gpu_prof: bool = False


def get_suite(suite_name: str) -> list[BenchStep]:
    if suite_name == "batch1_cal":
        return [
            BenchStep(
                "01_vanilla_dlaa_jit1",
                {
                    "rt_preset": "off",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=2.5,
            ),
            BenchStep(
                "02_pt_high_jit1_rr_off",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "03_pt_high_jit1_rr_on_at1",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_atrous": "1",
                    "pt_sh2": "0",
                },
                settle_s=3.5,
            ),
            BenchStep(
                "04_pt_high_jit1_rr_on_at0_raw",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_atrous": "0",
                    "pt_sh2": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "05_pt_high_jit1_rr_on_sh2_off",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_atrous": "1",
                    "pt_sh2": "1",
                },
                settle_s=2.8,
            ),
            BenchStep(
                "06_pt_high_jit1_rr_on_gloss032",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_atrous": "1",
                    "pt_sh2": "0",
                    "pt_gloss": "0.32",
                },
                settle_s=2.8,
            ),
        ]
    if suite_name == "rr_atrous":
        return [
            BenchStep(
                "01_rr_off_at3",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "02_rr_on_d_at0_raw",
                {
                    "rt_preset": "path_high",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_atrous": "0",
                },
                settle_s=3.5,
            ),
            BenchStep(
                "03_rr_on_d_at1",
                {
                    "rt_preset": "path_high",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_atrous": "1",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "04_rr_on_d_at3",
                {
                    "rt_preset": "path_high",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_atrous": "3",
                },
                settle_s=3.0,
            ),
        ]
    if suite_name == "sky_cal":
        return [
            BenchStep(
                "01_vanilla_ref",
                {
                    "rt_preset": "off",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=2.0,
            ),
            BenchStep(
                "02_pt_new_def_rr_at0",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_atrous": "0",
                },
                settle_s=2.8,
            ),
            BenchStep(
                "03_pt_bounce120_sky090_rr_at0",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_bounce": "1.20",
                    "pt_sky": "0.90",
                    "pt_atrous": "0",
                },
                settle_s=2.5,
            ),
            BenchStep(
                "04_pt_bounce115_spec130_rr_at1",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_bounce": "1.15",
                    "pt_spec": "1.30",
                    "pt_atrous": "1",
                },
                settle_s=2.5,
            ),
        ]
    if suite_name == "vanilla_vs_pt":
        return [
            BenchStep(
                "01_vanilla",
                {"rt_preset": "off", "upscaler": "dlss", "preset": "0", "dlss_rr": "0", "jitter": "1"},
                settle_s=2.5,
            ),
            BenchStep(
                "02_pt_high_rr_on",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=3.5,
            ),
        ]
    if suite_name == "cross_vendor_audit":
        return [
            BenchStep(
                "01_pt_high_rr_on",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=3.5,
            ),
            BenchStep(
                "02_pt_high_amd_intel_fsr3_rroff",
                {
                    "rt_preset": "path_high",
                    "upscaler": "fsr3",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=3.5,
            ),
            BenchStep(
                "03_pt_low_rr_on",
                {
                    "rt_preset": "path_low",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "04_hybrid_high_rroff",
                {
                    "rt_preset": "hybrid_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "1",
                },
                settle_s=3.0,
            ),
        ]
    if suite_name == "spec_debug":
        return [
            BenchStep(
                "01_pt_spec_xray",
                {
                    "rt_preset": "path_high",
                    "upscaler": "off",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "0",
                    "pt_reset": "1",
                    "pt_debug": "3",
                    "rt_refl_debug": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "02_pt_diff_xray",
                {
                    "rt_preset": "path_high",
                    "upscaler": "off",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "0",
                    "pt_debug": "2",
                    "rt_refl_debug": "0",
                },
                settle_s=2.5,
            ),
            BenchStep(
                "03_pt_final_dlaa_rr",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_debug": "0",
                    "rt_refl_debug": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "04_pt_final_balanced_rr",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "2",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_debug": "0",
                    "rt_refl_debug": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "05_hybrid_refl_xray",
                {
                    "rt_preset": "hybrid_high",
                    "upscaler": "off",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "0",
                    "pt_debug": "0",
                    "rt_refl_debug": "2",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "06_hybrid_final_dlaa_rr",
                {
                    "rt_preset": "hybrid_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_debug": "0",
                    "rt_refl_debug": "0",
                },
                settle_s=3.0,
            ),
        ]
    if suite_name == "brightness_diag":
        return [
            BenchStep(
                "01_vanilla",
                {
                    "rt_preset": "off",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_debug": "0",
                },
                settle_s=2.5,
            ),
            BenchStep(
                "02_hybrid_high",
                {
                    "rt_preset": "hybrid_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_debug": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "03_pt_default",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_debug": "0",
                },
                settle_s=3.5,
            ),
            BenchStep(
                "04_pt_sky0",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_sky": "0.0",
                    "pt_debug": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "05_pt_sky0_mb0",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_sky": "0.0",
                    "pt_mb": "0.0",
                    "pt_debug": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "06_pt_sky025",
                {
                    "rt_preset": "path_high",
                    "upscaler": "dlss",
                    "preset": "0",
                    "dlss_rr": "1",
                    "dlss_rr_preset": "4",
                    "jitter": "1",
                    "pt_reset": "1",
                    "pt_sky": "0.25",
                    "pt_debug": "0",
                },
                settle_s=3.0,
            ),
            BenchStep(
                "07_pt_diff_xray_default",
                {
                    "rt_preset": "path_high",
                    "upscaler": "off",
                    "preset": "0",
                    "dlss_rr": "0",
                    "jitter": "0",
                    "pt_reset": "1",
                    "pt_debug": "2",
                },
                settle_s=3.0,
            ),
        ]
    if suite_name == "travel_test":
        return [
            BenchStep(
                "01_warp_hunters_dream",
                {
                    "warp_lamp": "2102950",
                },
                settle_s=5.0,
                capture_ab=False,
            ),
            BenchStep(
                "02_cross_map_coord_bonfire",
                {
                    "teleport": "[m24_01] | Pos=(-252.12, -35.15, 37.72) Cam=(yaw=122.29, pitch=+6.96, rot=-57.23)",
                },
                settle_s=6.5,
                capture_ab=False,
            ),
        ]
    raise SystemExit(f"Unknown suite: {suite_name}")


def parse_kv_file(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    if not path.exists():
        return out
    try:
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                out[k.strip()] = v.strip()
    except OSError:
        pass
    return out


def wait_for_status(
    status_path: Path,
    predicate,
    timeout_s: float,
    proc: subprocess.Popen,
    label: str,
) -> dict[str, str]:
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout_s:
        if proc.poll() is not None:
            raise RuntimeError(f"Game exited early (rc={proc.returncode}) while waiting for {label}")
        st = parse_kv_file(status_path)
        if st and predicate(st):
            return st
        time.sleep(0.15)
    raise TimeoutError(f"Timed out after {timeout_s:.1f}s waiting for {label} (last status={parse_kv_file(status_path)})")


def send_cmd(cmd_path: Path, ack_path: Path, seq: int, kv: dict[str, str], proc: subprocess.Popen, timeout_s: float = 15.0) -> None:
    lines = [f"seq={seq}"] + [f"{k}={v}" for k, v in kv.items()]
    tmp = cmd_path.with_suffix(".tmp")
    tmp.write_text("\n".join(lines) + "\n", encoding="utf-8")
    tmp.replace(cmd_path)
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout_s:
        if proc.poll() is not None:
            raise RuntimeError(f"Game exited early (rc={proc.returncode}) waiting for cmd ack seq={seq}")
        ack = parse_kv_file(ack_path)
        if ack.get("seq") == str(seq):
            return
        time.sleep(0.1)
    raise TimeoutError(f"Timed out waiting for cmd ack seq={seq}")


RAW_NAME_RE = re.compile(r"f(\d+)_final_(\d+)x(\d+)_(rgba|bgra)\.raw$")


def capture_png(
    trig_path: Path,
    raw_dir: Path,
    out_png: Path,
    proc: subprocess.Popen,
    timeout_s: float = 15.0,
) -> dict[str, float]:
    before = set(raw_dir.glob("f*_final_*.raw"))
    trig_path.write_text("1\n", encoding="utf-8")
    t0 = time.monotonic()
    new_raw: Path | None = None
    while time.monotonic() - t0 < timeout_s:
        if proc.poll() is not None:
            raise RuntimeError(f"Game exited early (rc={proc.returncode}) during frame dump")
        after = set(raw_dir.glob("f*_final_*.raw")) - before
        if after:
            cand = sorted(after)[0]
            m = RAW_NAME_RE.match(cand.name)
            if m:
                w, h = int(m.group(2)), int(m.group(3))
                expected = w * h * 4
                if cand.stat().st_size == expected:
                    new_raw = cand
                    break
        time.sleep(0.1)
    if new_raw is None:
        raise TimeoutError(f"Timed out waiting for raw final frame dump in {raw_dir}")

    m = RAW_NAME_RE.match(new_raw.name)
    assert m is not None
    w, h, fmt = int(m.group(2)), int(m.group(3)), m.group(4)
    data = np.fromfile(new_raw, dtype=np.uint8).reshape((h, w, 4))
    rgb = data[:, :, [2, 1, 0]] if fmt == "bgra" else data[:, :, :3]
    Image.fromarray(rgb, mode="RGB").save(out_png, compress_level=4)
    try:
        new_raw.unlink()
    except OSError:
        pass

    # Compute fast, objective image quality telemetry on the captured frame (excluding bottom/top 2% HUD edges).
    rf = rgb.astype(np.float32) / 255.0
    luma = 0.2126 * rf[:, :, 0] + 0.7152 * rf[:, :, 1] + 0.0722 * rf[:, :, 2]
    # Center 60% crop avoids Bloodborne's top-left vials/bullets HUD.
    y0, y1 = int(h * 0.15), int(h * 0.92)
    x0, x1 = int(w * 0.15), int(w * 0.85)
    lc = luma[y0:y1, x0:x1]
    # Discrete Laplacian energy (sharpness / high-frequency detail).
    lap = (
        -4.0 * lc[1:-1, 1:-1]
        + lc[:-2, 1:-1]
        + lc[2:, 1:-1]
        + lc[1:-1, :-2]
        + lc[1:-1, 2:]
    )
    # Dark-region high-frequency noise proxy (std of Laplacian where luma in [0.01, 0.12]).
    dark_mask = (lc[1:-1, 1:-1] >= 0.01) & (lc[1:-1, 1:-1] <= 0.12)
    dark_lap_std = float(np.std(lap[dark_mask])) if np.any(dark_mask) else 0.0
    return {
        "width": float(w),
        "height": float(h),
        "mean_luma": float(np.mean(lc)),
        "p05_luma": float(np.percentile(lc, 5)),
        "p50_luma": float(np.percentile(lc, 50)),
        "p95_luma": float(np.percentile(lc, 95)),
        "sharpness_lap_var": float(np.var(lap) * 1e4),
        "dark_noise_lap_std": float(dark_lap_std * 1e3),
    }


def parse_ab_snapshots(ab_path: Path) -> list[dict[str, str]]:
    if not ab_path.exists():
        return []
    text = ab_path.read_text(encoding="utf-8", errors="replace")
    blocks = re.findall(r"=== \[AB-SNAPSHOT #(\d+) BEGIN\].*?=== \[AB-SNAPSHOT #\1 END\] ===", text, re.S)
    results: list[dict[str, str]] = []
    for m in re.finditer(
        r"=== \[AB-SNAPSHOT #(\d+) BEGIN\](.*?)=== \[AB-SNAPSHOT #\1 END\] ===",
        text,
        re.S,
    ):
        body = m.group(2)
        entry: dict[str, str] = {"id": m.group(1)}
        for key, pat in [
            ("gpu_busy_ms", r"HW_GPU_Busy=([0-9.]+)\s*ms"),
            ("fps", r"Perf \([^)]+\): FPS=([0-9.]+)"),
            ("base_fps", r"Base ([0-9.]+) FPS"),
            ("vram_gb", r"VRAM Proc ([0-9.]+) GB"),
            ("up_ms", r"9a\.Upscaler ([0-9.]+)"),
            ("rt_bvh_ms", r"\[RTBVH\] ([0-9.]+) ms"),
            ("rt_sh_ms", r"\[RTShadows\] mode=\S+ \| ([0-9.]+) ms"),
            ("rt_rdi_ms", r"\[RtRestirDi\] mode=\S+ ([0-9.]+) ms"),
            ("rt_rdi_vis", r"\[RtRestirDi\].*?Vis=(\d+%)"),
            ("rt_hg_cells", r"\[RTHashGrid\].*?Cells=(\d+/\d+)"),
            ("rt_hg_drop", r"\[RTHashGrid\].*?Drop=(\d+)"),
            ("rt_pt_ms", r"\[RTPathTracing\] mode=\S+ ([0-9.]+) ms"),
            ("rt_pt_tr_ms", r"\[RTPathTracing\].*?Tr=([0-9.]+)"),
            ("rt_pt_at_ms", r"\[RTPathTracing\].*?AT=([0-9.]+)"),
            ("rt_pt_spec", r"\[RTPathTracing\].*?Spec=(\d+)"),
            ("rt_pt_hash_geo", r"\[RTPathTracing\].*?HashGeo=(\d+%)"),
            ("rt_pt_sky", r"\[RTPathTracing\].*?Sky=(\d+%)"),
            ("rt_pt_sh2", r"\[RTPathTracing\].*?Sh2=(\d+)"),
            ("pt_tune", r"\[PT-Tune\] ([^\n]+)"),
        ]:
            mm = re.search(pat, body)
            if mm:
                entry[key] = mm.group(1)
        results.append(entry)
    return results


def cleanup_processes() -> None:
    subprocess.run(["pkill", "-9", "-x", "bb-vulkan"], check=False, stderr=subprocess.DEVNULL)
    subprocess.run(["pkill", "-9", "-x", "gamescope"], check=False, stderr=subprocess.DEVNULL)
    subprocess.run(["pkill", "-9", "-x", "gamescope.real"], check=False, stderr=subprocess.DEVNULL)
    subprocess.run(["pkill", "-9", "-x", "gamescope-wl"], check=False, stderr=subprocess.DEVNULL)


def main() -> int:
    ap = argparse.ArgumentParser(description="Autonomous headless RT/PT benchmark runner")
    ap.add_argument(
        "--suite",
        default="batch1_cal",
        choices=["batch1_cal", "rr_atrous", "vanilla_vs_pt", "sky_cal", "cross_vendor_audit", "spec_debug", "brightness_diag", "travel_test"],
    )
    ap.add_argument(
        "--mode",
        default="quiet",
        choices=["quiet", "perf", "cap170_fg"],
        help="quiet: fps_cap=60 fg=0 (low heat/fans for visual sweeps); "
        "perf: fps_cap=0 fg=0 (pure uncapped GPU ms); cap170_fg: fps_cap=170 fg=dlss_2x",
    )
    ap.add_argument("--width", type=int, default=2560)
    ap.add_argument("--height", type=int, default=1440)
    ap.add_argument("--refresh", type=int, default=170)
    ap.add_argument("--no-freeze", action="store_true", help="Do not enable WorldFreeze during A/B steps")
    ap.add_argument("--out-dir", type=Path, default=None, help="Output directory for PNGs & report")
    ap.add_argument("--load-timeout", type=float, default=65.0)
    args = ap.parse_args()

    stamp = dt.datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = args.out_dir or (REPO_ROOT / "logs" / f"autobench_{args.suite}_{stamp}")
    raw_dir = out_dir / "raw"
    out_dir.mkdir(parents=True, exist_ok=True)
    raw_dir.mkdir(parents=True, exist_ok=True)

    cmd_path = out_dir / "cmd.txt"
    status_path = Path(str(cmd_path) + ".status")
    ack_path = Path(str(cmd_path) + ".ack")
    trig_path = out_dir / "dump.trig"
    gs_log_path = out_dir / "gamescope_stdout.log"

    ab_before = set((REPO_ROOT / "logs").glob("ab_snapshots_*.txt"))

    # Rule #23 invariant: snapshot user's `bbport.ini` before launch and restore byte-for-byte on
    # exit so temporary headless benchmark settings (`fps_cap=60`, `rt_preset`, `dlss_rr`) NEVER
    # leak into `bbport.ini` when `quit=1` triggers graceful shutdown save.
    ini_path = REPO_ROOT / "bbport.ini"
    ini_backup = ini_path.read_bytes() if ini_path.exists() else None
    if ini_backup is not None and args.mode != "cap170_fg":
        # Disable Frame Generation during headless quiet/perf runs (restored byte-for-byte in finally).
        ini_text = ini_backup.decode("utf-8", errors="replace")
        ini_text = re.sub(r"(?m)^frame_generation=.*$", "frame_generation=off", ini_text)
        ini_path.write_text(ini_text, encoding="utf-8")

    env = os.environ.copy()
    env.update(
        {
            "BB_PREBUILT": "1",
            "BB_AUDIO": "none",
            "SDL_AUDIODRIVER": "dummy",
            "BB_BOOT_SPLASH": "0",
            "BB_AUTOBENCH_AUTOLOAD": "1",
            "BB_AUTOBENCH_CMD": str(cmd_path),
            "BB_FINAL_DUMP_TRIGGER": str(trig_path),
            "BB_DUMP_DIR": str(raw_dir),
            "BB_FPS_LIMIT": "60" if args.mode == "quiet" else ("170" if args.mode == "cap170_fg" else "0"),
        }
    )

    gamescope_bin = os.path.expanduser("~/.local/bin/gamescope")
    if not os.path.exists(gamescope_bin):
        gamescope_bin = "gamescope"

    launch_cmd = [
        gamescope_bin,
        "--backend",
        "headless",
        "-W",
        str(args.width),
        "-H",
        str(args.height),
        "-w",
        str(args.width),
        "-h",
        str(args.height),
        "-r",
        str(args.refresh),
        "--",
        "./run.sh",
    ]
    print(f"[autobench] Launching invisible headless suite='{args.suite}' -> {out_dir}")
    gs_fp = gs_log_path.open("wb")
    proc = subprocess.Popen(
        launch_cmd,
        cwd=str(REPO_ROOT),
        env=env,
        stdout=gs_fp,
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )

    steps = get_suite(args.suite)
    report_rows: list[dict] = []
    seq = 1
    try:
        st = wait_for_status(
            status_path,
            lambda s: s.get("in_world") == "1" and int(s.get("in_world_frames", "0")) >= 90,
            timeout_s=args.load_timeout,
            proc=proc,
            label="3D world load + fade-in",
        )
        print(f"[autobench] In-world ready: {st.get('loc', 'unknown')}")

        init_cmd: dict[str, str] = {}
        if not args.no_freeze:
            init_cmd["world_freeze"] = "1"
        if args.mode == "quiet":
            init_cmd["fps_cap"] = "60"
            init_cmd["fg"] = "0"
        elif args.mode == "perf":
            init_cmd["fps_cap"] = "0"
            init_cmd["fg"] = "0"
        elif args.mode == "cap170_fg":
            init_cmd["fps_cap"] = "170"
            init_cmd["fg"] = "2"
        if init_cmd:
            send_cmd(cmd_path, ack_path, seq, init_cmd, proc)
            seq += 1
            time.sleep(0.5)

        for idx, step in enumerate(steps, start=1):
            print(f"[autobench] Step {idx}/{len(steps)}: {step.name} ...")
            send_cmd(cmd_path, ack_path, seq, step.params, proc)
            seq += 1
            time.sleep(step.settle_s)
            st_step = wait_for_status(
                status_path,
                lambda s: s.get("in_world") == "1",
                timeout_s=35.0,
                proc=proc,
                label=f"in_world after {step.name}",
            )
            print(f"  loc: {st_step.get('loc', 'unknown')}")

            png_path = out_dir / f"{step.name}.png"
            img_stats = capture_png(trig_path, raw_dir, png_path, proc)

            ab_entry: dict[str, str] = {}
            if step.capture_ab:
                prev_st = parse_kv_file(status_path)
                prev_ab_id = int(prev_st.get("ab_last_id", "0"))
                send_cmd(cmd_path, ack_path, seq, {"snap_ab": "1"}, proc)
                seq += 1
                wait_for_status(
                    status_path,
                    lambda s, target=prev_ab_id + 1: int(s.get("ab_last_id", "0")) >= target
                    and s.get("ab_state") in ("0", "3"),
                    timeout_s=35.0,
                    proc=proc,
                    label=f"A/B snapshot #{prev_ab_id + 1} ({step.name})",
                )
                ab_files = sorted((REPO_ROOT / "logs").glob("ab_snapshots_*.txt"), key=lambda p: p.stat().st_mtime)
                ab_new = [p for p in ab_files if p not in ab_before]
                ab_target = ab_new[-1] if ab_new else (ab_files[-1] if ab_files else None)
                if ab_target:
                    snaps = parse_ab_snapshots(ab_target)
                    if snaps:
                        ab_entry = snaps[-1]

            row = {
                "step": step.name,
                "params": step.params,
                "png": str(png_path),
                "image": img_stats,
                "telemetry": ab_entry,
            }
            report_rows.append(row)
            print(
                f"  -> Busy={ab_entry.get('gpu_busy_ms', '?')}ms "
                f"PT={ab_entry.get('rt_pt_ms', '-')}ms "
                f"RDI={ab_entry.get('rt_rdi_ms', '-')}ms "
                f"Up={ab_entry.get('up_ms', '?')}ms "
                f"HG={ab_entry.get('rt_hg_cells', '-')}(Drp={ab_entry.get('rt_hg_drop', '-')}) "
                f"HashGeo={ab_entry.get('rt_pt_hash_geo', '-')} "
                f"VRAM={ab_entry.get('vram_gb', '?')}GB | "
                f"Luma={img_stats['mean_luma']:.3f} Sharp={img_stats['sharpness_lap_var']:.2f} "
                f"DarkNoise={img_stats['dark_noise_lap_std']:.2f}"
            )

        # Clean graceful shutdown
        try:
            send_cmd(cmd_path, ack_path, seq, {"world_freeze": "0", "quit": "1"}, proc, timeout_s=5.0)
        except Exception:
            pass
        try:
            proc.wait(timeout=8.0)
        except subprocess.TimeoutExpired:
            os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
            try:
                proc.wait(timeout=4.0)
            except subprocess.TimeoutExpired:
                cleanup_processes()
    finally:
        gs_fp.close()
        cleanup_processes()
        if ini_backup is not None:
            try:
                ini_path.write_bytes(ini_backup)
            except OSError:
                pass

    # Detect cold-PSO driver background `[vkrt] Analysis` skew (EXP-06)
    gs_text = gs_log_path.read_text(encoding="utf-8", errors="replace") if gs_log_path.exists() else ""
    cold_pso_skew = "[vkrt] Analysis" in gs_text
    if cold_pso_skew:
        print("[autobench] WARNING: '[vkrt] Analysis' cold-PSO background compile detected; "
              "re-run once for warm-cache GPU ms numbers.")

    # Write JSON + Markdown summary report
    (out_dir / "results.json").write_text(json.dumps(report_rows, indent=2), encoding="utf-8")
    md_lines = [
        f"# Autonomous Headless RT/PT Benchmark — `{args.suite}` ({stamp})",
        "",
        f"- Output dir: `{out_dir}`",
        f"- Resolution: `{args.width}x{args.height} @ {args.refresh} Hz` (`gamescope --backend headless`, `BB_AUDIO=none`)",
        f"- WorldFreeze: `{'OFF' if args.no_freeze else 'ON'}`",
        f"- Cold-PSO `[vkrt] Analysis` skew: `{'YES (re-run for warm perf)' if cold_pso_skew else 'NO (warm cache)'}`",
        "",
        "| Step | GPU Busy | PT (Tr/AT) | ReSTIR DI | Upscaler | HashGrid (Drop) | HashGeo / Sky | Spec Rays | VRAM | Mean Luma | Sharpness | Dark Noise |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for r in report_rows:
        t = r["telemetry"]
        im = r["image"]
        pt_s = f"{t.get('rt_pt_ms', '-')} ({t.get('rt_pt_tr_ms', '-')}/{t.get('rt_pt_at_ms', '-')})" if "rt_pt_ms" in t else "-"
        hg_s = f"{t.get('rt_hg_cells', '-')} ({t.get('rt_hg_drop', '-')})" if "rt_hg_cells" in t else "-"
        hgeo = f"{t.get('rt_pt_hash_geo', '-')} / {t.get('rt_pt_sky', '-')}" if "rt_pt_hash_geo" in t else "-"
        md_lines.append(
            f"| `{r['step']}` | {t.get('gpu_busy_ms', '-')} ms | {pt_s} | "
            f"{t.get('rt_rdi_ms', '-')} ({t.get('rt_rdi_vis', '-')}) | {t.get('up_ms', '-')} ms | "
            f"{hg_s} | {hgeo} | {t.get('rt_pt_spec', '-')} | {t.get('vram_gb', '-')} GB | "
            f"{im['mean_luma']:.3f} | {im['sharpness_lap_var']:.2f} | {im['dark_noise_lap_std']:.2f} |"
        )
    summary_md = out_dir / "summary.md"
    summary_md.write_text("\n".join(md_lines) + "\n", encoding="utf-8")
    print(f"[autobench] DONE! Summary -> {summary_md}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
