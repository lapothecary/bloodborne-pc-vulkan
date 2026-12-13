#!/usr/bin/env python3
"""Scripted 50x live-switch soak test for Bloodborne PC Vulkan (Step 7a).

Drives a running bb-vulkan session via BB_PRESET_FILE across 50 rapid transitions
of (resolution x aspect x upscaler x preset x aa_mode), then verifies:
  - Process survived all switches (no crash/abort/hang)
  - 0 NVRM Xid kernel GPU errors (when dmesg is readable)
  - 0 GPU stall reports / DeviceLost / VK_ERROR_DEVICE_LOST
  - 0 BB-FAULT / Assertion / Segmentation fault lines
  - 0 UI extent mismatch / Vulkan validation error lines

Usage:
  python3 tools/soak_live_switch.py --dry-run
  python3 tools/soak_live_switch.py --check-log logs/20261212_120000.log
  python3 tools/soak_live_switch.py --switches 50 --interval 1.0 --warmup 8.0
"""

from __future__ import annotations

import argparse
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path


# Exact BbSettings enum values from gpu/shim/bbport_settings.h & bbport_settings.cpp
PRESET_NATIVE = 0
PRESET_QUALITY = 1
PRESET_BALANCED = 2
PRESET_PERFORMANCE = 3

UPSCALER_OFF = 0
UPSCALER_FSR3 = 1
UPSCALER_FSR4 = 2
UPSCALER_FSR411 = 3
UPSCALER_TAA = 4
UPSCALER_DLSS = 5

ASPECT_16X10 = 2
ASPECT_16X9 = 3
ASPECT_21X9 = 4

AA_OFF = 0
AA_FXAA = 1
AA_TAA = 2
AA_DLAA = 3
AA_DLAA_CNN = 4
AA_SMAA = 5
AA_SMAA_T2X = 6

# Output indices inside BbSettings::Outputs(aspect)
OUT_16X9_720P = 3     # 1280x720
OUT_16X9_1080P = 6    # 1920x1080
OUT_16X9_1440P = 7    # 2560x1440
OUT_16X9_4K = 9       # 3840x2160
OUT_16X9_5K = 10      # 5120x2880

OUT_16X10_1200P = 5   # 1920x1200
OUT_16X10_1600P = 6   # 2560x1600

OUT_21X9_1080P = 3    # 2560x1080
OUT_21X9_1440P = 4    # 3440x1440


@dataclass(frozen=True)
class SwitchStep:
    label: str
    preset: int
    output_idx: int
    upscaler: int
    aspect: int
    aa_mode: int

    def format_line(self) -> str:
        return f"{self.preset} {self.output_idx} {self.upscaler} {self.aspect} {self.aa_mode}\n"


def build_schedule(count: int) -> list[SwitchStep]:
    """Deterministic high-stress live-switch matrix covering every known regression vector."""
    cycle = [
        # 1. Classic Xid 31 / 25% quadrant repros: 1440p -> 5K -> 1440p -> 1080p -> 4K
        SwitchStep("1440p Off+DLAA", PRESET_NATIVE, OUT_16X9_1440P, UPSCALER_OFF, ASPECT_16X9, AA_DLAA),
        SwitchStep("5K Off+TAAU", PRESET_NATIVE, OUT_16X9_5K, UPSCALER_OFF, ASPECT_16X9, AA_TAA),
        SwitchStep("1440p Off+TAA", PRESET_NATIVE, OUT_16X9_1440P, UPSCALER_OFF, ASPECT_16X9, AA_TAA),
        SwitchStep("1080p Off+FXAA", PRESET_NATIVE, OUT_16X9_1080P, UPSCALER_OFF, ASPECT_16X9, AA_FXAA),
        SwitchStep("4K TAAU Quality", PRESET_QUALITY, OUT_16X9_4K, UPSCALER_TAA, ASPECT_16X9, AA_TAA),
        # 2. Upscaler hot-swaps at 1440p & 4K (DLSS / FSR 3.1 / FSR 4 / TAAU / Off)
        SwitchStep("1440p DLSS Quality", PRESET_QUALITY, OUT_16X9_1440P, UPSCALER_DLSS, ASPECT_16X9, AA_OFF),
        SwitchStep("4K DLSS Balanced", PRESET_BALANCED, OUT_16X9_4K, UPSCALER_DLSS, ASPECT_16X9, AA_OFF),
        SwitchStep("1440p FSR3 Quality", PRESET_QUALITY, OUT_16X9_1440P, UPSCALER_FSR3, ASPECT_16X9, AA_OFF),
        SwitchStep("4K FSR3 Performance", PRESET_PERFORMANCE, OUT_16X9_4K, UPSCALER_FSR3, ASPECT_16X9, AA_OFF),
        SwitchStep("1440p Off+SMAA_T2X", PRESET_NATIVE, OUT_16X9_1440P, UPSCALER_OFF, ASPECT_16X9, AA_SMAA_T2X),
        # 3. Aspect ratio switches (16:9 <-> 16:10 <-> 21:9) exercising UI target reallocation
        SwitchStep("16:10 2560x1600 Off+TAA", PRESET_NATIVE, OUT_16X10_1600P, UPSCALER_OFF, ASPECT_16X10, AA_TAA),
        SwitchStep("21:9 3440x1440 FSR3 Quality", PRESET_QUALITY, OUT_21X9_1440P, UPSCALER_FSR3, ASPECT_21X9, AA_OFF),
        SwitchStep("21:9 2560x1080 Off+FXAA", PRESET_NATIVE, OUT_21X9_1080P, UPSCALER_OFF, ASPECT_21X9, AA_FXAA),
        SwitchStep("16:10 1920x1200 Off+SMAA", PRESET_NATIVE, OUT_16X10_1200P, UPSCALER_OFF, ASPECT_16X10, AA_SMAA),
        SwitchStep("16:9 720p Off+Off", PRESET_NATIVE, OUT_16X9_720P, UPSCALER_OFF, ASPECT_16X9, AA_OFF),
        # 4. Extreme downsize <-> upsize bounce + FSR 4 / DLAA CNN / TAAU Native
        SwitchStep("5K DLSS Performance", PRESET_PERFORMANCE, OUT_16X9_5K, UPSCALER_DLSS, ASPECT_16X9, AA_OFF),
        SwitchStep("1080p Off+DLAA_CNN", PRESET_NATIVE, OUT_16X9_1080P, UPSCALER_OFF, ASPECT_16X9, AA_DLAA_CNN),
        SwitchStep("4K Off+Off (ReducedProxy)", PRESET_NATIVE, OUT_16X9_4K, UPSCALER_OFF, ASPECT_16X9, AA_OFF),
        SwitchStep("1440p FSR4 Quality", PRESET_QUALITY, OUT_16X9_1440P, UPSCALER_FSR4, ASPECT_16X9, AA_OFF),
        SwitchStep("1440p TAAU Balanced", PRESET_BALANCED, OUT_16X9_1440P, UPSCALER_TAA, ASPECT_16X9, AA_TAA),
        SwitchStep("5K FSR3 Quality", PRESET_QUALITY, OUT_16X9_5K, UPSCALER_FSR3, ASPECT_16X9, AA_OFF),
        SwitchStep("1440p Off+Off", PRESET_NATIVE, OUT_16X9_1440P, UPSCALER_OFF, ASPECT_16X9, AA_OFF),
        SwitchStep("4K Off+DLAA", PRESET_NATIVE, OUT_16X9_4K, UPSCALER_OFF, ASPECT_16X9, AA_DLAA),
        SwitchStep("1440p FSR4.1.1 Quality", PRESET_QUALITY, OUT_16X9_1440P, UPSCALER_FSR411, ASPECT_16X9, AA_OFF),
        SwitchStep("1440p Off+TAA (settle)", PRESET_NATIVE, OUT_16X9_1440P, UPSCALER_OFF, ASPECT_16X9, AA_TAA),
    ]
    return [cycle[i % len(cycle)] for i in range(count)]


# Patterns that must NEVER appear in a healthy live-switch soak session.
FATAL_LOG_PATTERNS: list[tuple[str, re.Pattern[str]]] = [
    ("NVRM Xid", re.compile(r"NVRM:.*Xid\b", re.IGNORECASE)),
    ("GPU stall report", re.compile(r"GPU stall report", re.IGNORECASE)),
    ("DeviceLost", re.compile(r"DeviceLost|VK_ERROR_DEVICE_LOST", re.IGNORECASE)),
    ("BB-FAULT", re.compile(r"BB-FAULT|Segmentation fault|SIGSEGV|SIGBUS|SIGABRT", re.IGNORECASE)),
    ("Assertion", re.compile(r"Assertion .* failed", re.IGNORECASE)),
    ("UI extent mismatch", re.compile(r"UI:.*(mismatch|out of bounds|invalid extent)", re.IGNORECASE)),
    ("Vulkan validation error", re.compile(r"VUID-[^\s]+|Validation Error:", re.IGNORECASE)),
]


def audit_log_text(text: str, require_live_switches: int = 0) -> tuple[bool, list[str], dict[str, int]]:
    """Scan session log text and return (ok, failure_reasons, summary_counts)."""
    failures: list[str] = []
    for name, pattern in FATAL_LOG_PATTERNS:
        matches = [line.strip() for line in text.splitlines() if pattern.search(line)]
        if matches:
            failures.append(f"{name} ({len(matches)}x): {matches[0][:180]}")

    counts = {
        "output_res_live": len(re.findall(r"Output resolution: \d+x\d+ \(live\)", text)),
        "ui_live": len(re.findall(r"UI: (?:native composition )?\d+x\d+", text)),
        "display_live": len(re.findall(r"Display: host buffer \d+x\d+ \(live\)", text)),
        "taa_taau_init": len(re.findall(r"TAAU?: \d+x\d+", text)),
    }
    if require_live_switches > 0 and counts["output_res_live"] < require_live_switches:
        failures.append(
            f"Expected at least {require_live_switches} live output switches, saw {counts['output_res_live']}"
        )
    return (len(failures) == 0, failures, counts)


def read_dmesg_xids() -> list[str] | None:
    """Return all NVRM Xid lines from dmesg, or None if dmesg is restricted."""
    try:
        proc = subprocess.run(
            ["dmesg"], capture_output=True, text=True, timeout=5, check=False
        )
    except OSError:
        return None
    if proc.returncode != 0:
        return None
    return [line.strip() for line in proc.stdout.splitlines() if re.search(r"NVRM:.*Xid\b", line)]


def atomic_write(path: Path, content: str) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(content, encoding="utf-8")
    os.replace(tmp, path)


def run_dry_self_test(switches: int) -> int:
    schedule = build_schedule(switches)
    assert len(schedule) == switches
    for step in schedule:
        parts = step.format_line().strip().split()
        assert len(parts) == 5, f"bad format: {parts}"
        preset, out_idx, up, aspect, aa = (int(x) for x in parts)
        assert 0 <= preset <= 4
        assert 0 <= out_idx <= 10
        assert 0 <= up <= 5
        assert aspect in (ASPECT_16X10, ASPECT_16X9, ASPECT_21X9)
        assert 0 <= aa <= 6

    good_log = (
        "Output resolution: 2560x1440 (live)\n"
        "Output resolution: 5120x2880 (live)\n"
        "UI: 5120x2880 B8G8R8A8Unorm (live)\n"
        "TAAU: 2560x1440 -> 5120x2880 (32-bit float history)\n"
    )
    ok, fails, counts = audit_log_text(good_log, require_live_switches=2)
    assert ok and not fails and counts["output_res_live"] == 2

    bad_log = (
        "Output resolution: 5120x2880 (live)\n"
        "GPU stall report: 2450ms\n"
        "BB-FAULT at 0x1234\n"
    )
    ok_bad, fails_bad, _ = audit_log_text(bad_log)
    assert not ok_bad and len(fails_bad) == 2

    print(f"[soak_live_switch] dry-run PASS: {switches} switches validated, log auditor self-test OK.")
    return 0


def run_live_soak(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent
    workspace_root = repo_root.parent
    launcher = Path(args.launch_script) if args.launch_script else (workspace_root / "VULKAN_PLAY.sh")
    if not launcher.exists():
        print(f"[soak_live_switch] ERROR: launch script not found: {launcher}", file=sys.stderr)
        return 2

    schedule = build_schedule(args.switches)
    before_xids = read_dmesg_xids()
    xid_baseline = len(before_xids) if before_xids is not None else -1

    with tempfile.TemporaryDirectory(prefix="bb_soak_live_") as tmpdir:
        tmp = Path(tmpdir)
        preset_file = tmp / "preset.txt"
        log_file = Path(args.log_out) if args.log_out else (tmp / "soak_session.log")
        atomic_write(preset_file, schedule[0].format_line())

        env = os.environ.copy()
        env["BB_PRESET_FILE"] = str(preset_file)
        env["BB_SAVE_LOG"] = "0"
        env["BB_FRAME_STATS"] = "1"
        if args.config:
            env["BB_CONFIG"] = args.config

        print(f"[soak_live_switch] Launching {launcher} ({args.switches} switches, interval={args.interval:.2f}s)...")
        proc: subprocess.Popen[str] | None = None
        try:
            with log_file.open("w", encoding="utf-8", errors="replace") as lf:
                proc = subprocess.Popen(
                    ["bash", str(launcher)],
                    cwd=str(workspace_root),
                    env=env,
                    stdout=lf,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                )

                # Wait for warmup so the game enters rendering before rapid switches begin.
                warmup_end = time.monotonic() + args.warmup
                while time.monotonic() < warmup_end:
                    if proc.poll() is not None:
                        raise RuntimeError(f"Game exited prematurely during warmup (code={proc.returncode})")
                    time.sleep(0.25)

                for idx, step in enumerate(schedule, start=1):
                    if proc.poll() is not None:
                        raise RuntimeError(f"Game exited prematurely at switch {idx}/{args.switches} (code={proc.returncode})")
                    atomic_write(preset_file, step.format_line())
                    print(f"  [{idx:02d}/{args.switches:02d}] {step.label} -> {step.format_line().strip()}")
                    time.sleep(args.interval)

                # Settle briefly after the final switch.
                time.sleep(max(1.5, args.interval))
                if proc.poll() is not None:
                    raise RuntimeError(f"Game exited prematurely during settle (code={proc.returncode})")
        except RuntimeError as exc:
            print(f"[soak_live_switch] FAIL: {exc}", file=sys.stderr)
            return 1
        finally:
            if proc is not None and proc.poll() is None:
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                    proc.wait(timeout=3.0)
                except Exception:
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except Exception:
                        pass
            # Enforce clean teardown of any spawned probe / bb-vulkan child (Rule #4).
            subprocess.run(["pkill", "-9", "-x", "probe"], check=False, stderr=subprocess.DEVNULL)
            subprocess.run(["pkill", "-9", "-x", "bb-vulkan"], check=False, stderr=subprocess.DEVNULL)

        text = log_file.read_text(encoding="utf-8", errors="replace")
        min_expected = max(1, args.switches // 3)
        ok, failures, counts = audit_log_text(text, require_live_switches=min_expected)

        after_xids = read_dmesg_xids()
        if xid_baseline >= 0 and after_xids is not None and len(after_xids) > xid_baseline:
            new_xids = after_xids[xid_baseline:]
            ok = False
            failures.append(f"dmesg NVRM Xid ({len(new_xids)} new): {new_xids[0][:180]}")

        print(
            f"[soak_live_switch] Summary: output_switches={counts['output_res_live']}, "
            f"ui_reallocs={counts['ui_live']}, display_reallocs={counts['display_live']}, "
            f"taa_inits={counts['taa_taau_init']}, dmesg_xid_checked={xid_baseline >= 0}"
        )
        if not ok:
            print("[soak_live_switch] FAIL:", file=sys.stderr)
            for reason in failures:
                print(f"  - {reason}", file=sys.stderr)
            return 1

        print(f"[soak_live_switch] PASS: all {args.switches} live switches completed with 0 errors/stalls/Xids.")
        return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Bloodborne PC Vulkan 50x live-switch soak test.")
    parser.add_argument("--switches", type=int, default=50, help="Number of live switches (default: 50)")
    parser.add_argument("--interval", type=float, default=1.0, help="Seconds between switches (default: 1.0)")
    parser.add_argument("--warmup", type=float, default=8.0, help="Seconds before first switch (default: 8.0)")
    parser.add_argument("--launch-script", type=str, default="", help="Override launch script (default: ../VULKAN_PLAY.sh)")
    parser.add_argument("--config", type=str, default="", help="Optional BB_CONFIG .ini override")
    parser.add_argument("--log-out", type=str, default="", help="Optional path to keep full soak log")
    parser.add_argument("--check-log", type=str, default="", help="Audit an existing session log file and exit")
    parser.add_argument("--dry-run", action="store_true", help="Validate 50-switch schedule and log auditor without launching")
    args = parser.parse_args()

    if args.dry_run:
        return run_dry_self_test(args.switches)
    if args.check_log:
        p = Path(args.check_log)
        text = p.read_text(encoding="utf-8", errors="replace")
        ok, failures, counts = audit_log_text(text)
        print(f"[soak_live_switch] Log audit ({p.name}): {counts}")
        if not ok:
            for f in failures:
                print(f"  FAIL: {f}", file=sys.stderr)
            return 1
        print("[soak_live_switch] Log audit PASS (0 Xid / stall / fault / validation errors).")
        return 0
    return run_live_soak(args)


if __name__ == "__main__":
    raise SystemExit(main())
