#!/usr/bin/env python3
"""Analyze and plot Bloodborne PC Vulkan frametime traces AND CapFrameX .json captures.

Usage:
  python3 tools/plot_frametime.py logs/frametime_*.json [--out comparison.png] [--metric present|display]
  python3 tools/plot_frametime.py capture_a.json capture_b.json --out diff.png
"""
from __future__ import annotations

import argparse
import json
import math
import pathlib
import statistics
import sys


def pct(vals: list[float], p: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(len(s) * p / 100.0)))
    return s[idx]


def consecutive_buckets(vals: list[float]) -> tuple[float, float, float, float, float]:
    if len(vals) < 2:
        return (0.0, 0.0, 0.0, 0.0, 0.0)
    b2 = b4 = b8 = b12 = bgt = 0
    for i in range(1, len(vals)):
        d = abs(vals[i] - vals[i - 1])
        if d < 2.0:
            b2 += 1
        elif d < 4.0:
            b4 += 1
        elif d < 8.0:
            b8 += 1
        elif d < 12.0:
            b12 += 1
        else:
            bgt += 1
    inv = 100.0 / (len(vals) - 1)
    return (b2 * inv, b4 * inv, b8 * inv, b12 * inv, bgt * inv)


def load_trace(path: pathlib.Path) -> dict:
    raw = json.loads(path.read_text(encoding="utf-8-sig"))
    if raw.get("Format") == "bb_vulkan_frame_trace_v1":
        info = raw.get("Info", {})
        cd = raw.get("CaptureData", {})
        label = f"{path.stem} ({info.get('PresentMode','?')} cap={info.get('FpsCap','?')})"
        return {"kind": "bb_trace", "path": path, "label": label, "info": info, "cd": cd}
    # CapFrameX JSON
    info = raw.get("Info", {})
    cd = raw.get("Runs", [{}])[0].get("CaptureData", {})
    proc = info.get("ProcessName", path.stem)
    created = info.get("CreationDate", "")[:19]
    label = f"{proc} {created}"
    return {"kind": "capframex", "path": path, "label": label, "info": info, "cd": cd}


def summarize(trace: dict, top_n: int = 10) -> None:
    cd = trace["cd"]
    info = trace["info"]
    bp = [float(x) for x in cd.get("MsBetweenPresents", []) if x is not None and x > 0]
    dc = [float(x) for x in cd.get("MsBetweenDisplayChange", []) if x is not None and x > 0]
    ud = [float(x) for x in cd.get("MsUntilDisplayed", []) if x is not None and x > 0]
    qend = [float(x) for x in cd.get("MsUntilQueueEnd", []) if x is not None and x > 0]
    q2d = [float(x) for x in cd.get("MsQueueEndToDisplay", []) if x is not None and x > 0]
    gpu = [float(x) for x in (cd.get("GpuBusy") or cd.get("GpuActive") or []) if x is not None and x > 0]

    print("=" * 98)
    print(f"TRACE: {trace['path'].name} [{trace['kind']}]")
    if trace["kind"] == "bb_trace":
        print(
            f"  GPU={info.get('GPU')} | {info.get('Resolution')} {info.get('PresentMode')} "
            f"Cap={info.get('FpsCap')} Hz={info.get('RefreshHz')} (HW={info.get('HwRefreshMs')}ms) | "
            f"LL={info.get('LowLatency')} | PostBlit={info.get('PostBlitPace')} | "
            f"VK_EXT_present_timing={info.get('PresentTimingActive')} (stages={info.get('PresentTimingStages')}, hw_n={info.get('HwDisplayTimingCount')})"
        )
    else:
        print(
            f"  Process={info.get('ProcessName')} | API={info.get('ApiInfo')} | "
            f"Res={info.get('ResolutionInfo')} | Created={info.get('CreationDate')}"
        )

    def show_series(name: str, vals: list[float], show_diffs: bool = True) -> None:
        if not vals:
            return
        avg = statistics.mean(vals)
        sd = statistics.stdev(vals) if len(vals) > 1 else 0.0
        extra = ""
        if show_diffs:
            b2, b4, b8, b12, bgt = consecutive_buckets(vals)
            extra = f" | <2ms:{b2:5.1f}% <4ms:{b4:4.1f}% <8ms:{b8:4.1f}% >12ms:{bgt:4.1f}%"
        gt20 = sum(1 for x in vals if x > 20.0)
        gt25 = sum(1 for x in vals if x > 25.0)
        print(
            f"  {name:24s} (n={len(vals):4d}): avg={avg:6.2f} p50={pct(vals,50):6.2f} "
            f"p95={pct(vals,95):6.2f} p99={pct(vals,99):6.2f} p99.9={pct(vals,99.9):6.2f} "
            f"max={max(vals):6.2f} sd={sd:4.2f}{extra} | >20:{gt20} >25:{gt25}"
        )

    show_series("MsBetweenPresents", bp, True)
    show_series("MsBetweenDisplayChange", dc, True)
    show_series("MsUntilDisplayed", ud, False)
    show_series("MsUntilQueueEnd", qend, False)
    show_series("MsQueueEndToDisplay", q2d, False)
    show_series("GpuBusy / GpuActive", gpu, False)

    # Top worst frames with full stage diagnosis for bb_trace
    raw_bp = cd.get("MsBetweenPresents", [])
    if trace["kind"] == "bb_trace" and len(raw_bp) > 2:
        csm_b = cd.get("CsmBuilds", [])
        csm_f = cd.get("CsmFallbacks", [])
        csm_i = cd.get("CsmInvals", [])
        csm_dg = cd.get("CsmInvalDrawGroup", [])
        csm_sp = cd.get("CsmInvalSplits", [])
        csm_n = cd.get("CsmStaticNodes", [])
        has_csm = bool(csm_b or csm_f or csm_i)
        if has_csm:
            tot_b = sum(int(x) for x in csm_b)
            tot_f = sum(int(x) for x in csm_f)
            tot_i = sum(int(x) for x in csm_i)
            tot_dg = sum(int(x) for x in csm_dg)
            tot_sp = sum(int(x) for x in csm_sp)
            tot_n = sum(int(x) for x in csm_n)
            p50_bp = pct(bp, 50) if bp else 5.88
            spike_idxs = [i for i in range(1, len(raw_bp)) if raw_bp[i] > max(p50_bp * 1.25, p50_bp + 1.5)]
            def csm_near(idx: int) -> bool:
                for k in range(max(0, idx - 2), min(len(raw_bp), idx + 1)):
                    if ((k < len(csm_b) and csm_b[k] > 0) or
                        (k < len(csm_f) and csm_f[k] > 0) or
                        (k < len(csm_i) and csm_i[k] > 0)):
                        return True
                return False
            attr = sum(1 for idx in spike_idxs if csm_near(idx))
            print(
                f"  CSM Static Telemetry     : builds={tot_b} fallbacks={tot_f} invals={tot_i} "
                f"(drawGroup={tot_dg}, splits={tot_sp}) static_nodes={tot_n} | "
                f"spikes(>1.25x): {attr}/{len(spike_idxs)} had CSM build/fallback in [i-2..i]"
            )

        ranked = sorted(range(1, len(raw_bp)), key=lambda i: raw_bp[i], reverse=True)[:top_n]
        print(f"  Top {len(ranked)} worst MsBetweenPresents frames (stage breakdown):")
        for i in ranked:
            def g(k: str) -> float:
                arr = cd.get(k, [])
                return float(arr[i]) if i < len(arr) else 0.0
            fnum = int(cd.get("FrameNumber", [0] * (i + 1))[i])
            ts = g("TimeInSeconds")
            csm_tag = ""
            if has_csm:
                # Report frame i and immediate prior frame [i-1] (pipelined main->present offset)
                bi, fi, ii = int(g("CsmBuilds")), int(g("CsmFallbacks")), int(g("CsmInvals"))
                dgi, spi, ni = int(g("CsmInvalDrawGroup")), int(g("CsmInvalSplits")), int(g("CsmStaticNodes"))
                if (bi or fi or ii) == 0 and i > 0:
                    prev_b = int(csm_b[i - 1]) if i - 1 < len(csm_b) else 0
                    prev_f = int(csm_f[i - 1]) if i - 1 < len(csm_f) else 0
                    prev_i = int(csm_i[i - 1]) if i - 1 < len(csm_i) else 0
                    if prev_b or prev_f or prev_i:
                        prev_dg = int(csm_dg[i - 1]) if i - 1 < len(csm_dg) else 0
                        prev_sp = int(csm_sp[i - 1]) if i - 1 < len(csm_sp) else 0
                        prev_n = int(csm_n[i - 1]) if i - 1 < len(csm_n) else 0
                        csm_tag = f" csm[-1]=B{prev_b}/F{prev_f}/I{prev_i}(dg={prev_dg},sp={prev_sp},n={prev_n})"
                if not csm_tag and (bi or fi or ii):
                    csm_tag = f" csm=B{bi}/F{fi}/I{ii}(dg={dgi},sp={spi},n={ni})"
            print(
                f"    #{i:4d} f={fnum:6d} t={ts:5.2f}s | bp={g('MsBetweenPresents'):6.2f} dc={g('MsBetweenDisplayChange'):5.2f} "
                f"ud={g('MsUntilDisplayed'):5.2f} qend={g('MsUntilQueueEnd'):4.2f} | "
                f"wait_q={g('WaitQMs'):5.2f} acq={g('AcqMs'):4.2f} rec={g('RecMs'):4.2f} "
                f"w_sub={g('WaitSubMs'):4.2f} fl={g('FlushMs'):4.2f} w_gpu={g('WaitGpuMs'):5.2f} "
                f"pace={g('PaceMs'):5.2f}(+{g('PaceOverMs'):.2f}) pres={g('MsInPresentAPI'):4.2f} | "
                f"main={g('MainMs'):5.2f} gnm={g('GnmMs'):5.2f} sb={g('StageBMs'):5.2f} "
                f"gpu={g('GpuBusy'):4.2f} q={int(g('QueuedPresents'))} dr={int(g('Draws'))}{csm_tag}"
            )


def plot_traces(traces: list[dict], out_path: pathlib.Path, metric: str) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("NOTE: matplotlib not installed; skipping PNG plot (text summary printed above).", file=sys.stderr)
        return

    key = "MsBetweenDisplayChange" if metric == "display" else "MsBetweenPresents"
    fig, (ax1, ax2) = plt.subplots(
        2, 1, figsize=(14, 7.5), gridspec_kw={"height_ratios": [2.4, 1.0]}, dpi=130
    )
    colors = ["#2563eb", "#16a34a", "#9333ea", "#dc2626", "#ea580c"]
    bar_labels = []
    b_data = [[], [], [], [], []]

    for idx, tr in enumerate(traces):
        cd = tr["cd"]
        ts = cd.get("TimeInSeconds", [])
        vals = cd.get(key, [])
        if not vals or max(vals) <= 0:
            vals = cd.get("MsBetweenPresents", [])
            used_key = "MsBetweenPresents"
        else:
            used_key = key
        xs = ts[: len(vals)] if len(ts) >= len(vals) else list(range(len(vals)))
        # Drop frame 0 startup sentinel if 0
        pairs = [(x, y) for x, y in zip(xs, vals) if y is not None and y > 0]
        if not pairs:
            continue
        px, py = zip(*pairs)
        c = colors[idx % len(colors)]
        ax1.plot(px, py, linewidth=0.9, alpha=0.88, color=c, label=f"{tr['label']} [{used_key}]")
        b2, b4, b8, b12, bgt = consecutive_buckets(list(py))
        bar_labels.append(tr["label"][:42])
        for bi, bv in enumerate((b2, b4, b8, b12, bgt)):
            b_data[bi].append(bv)

    ax1.set_title(f"Frametime Comparison ({key})")
    ax1.set_xlabel("Time [s]")
    ax1.set_ylabel("Frametime [ms]")
    ax1.set_ylim(0, 45)
    ax1.grid(True, alpha=0.25)
    ax1.legend(loc="upper right", fontsize=8)

    if bar_labels:
        y_pos = list(range(len(bar_labels)))
        bucket_names = ["< 2ms", "< 4ms", "< 8ms", "< 12ms", "> 12ms"]
        bucket_colors = ["#2196f3", "#0277bd", "#ffb300", "#f57c00", "#c62828"]
        left = [0.0] * len(bar_labels)
        for bi in range(5):
            ax2.barh(y_pos, b_data[bi], left=left, color=bucket_colors[bi], label=bucket_names[bi], height=0.55)
            left = [l + v for l, v in zip(left, b_data[bi])]
        ax2.set_yticks(y_pos)
        ax2.set_yticklabels(bar_labels, fontsize=8)
        ax2.invert_yaxis()
        ax2.set_xlim(max(0.0, min(b_data[0]) - 5.0) if b_data[0] else 0.0, 100.0)
        ax2.set_xlabel("Consecutive frametime delta share [%]")
        ax2.set_title("Consecutive Frametime Differences (CapFrameX-style)")
        ax2.legend(loc="lower left", ncol=5, fontsize=8)
        ax2.grid(True, axis="x", alpha=0.25)

    plt.tight_layout()
    fig.savefig(out_path)
    print(f"Saved comparison chart -> {out_path}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze & plot bb_vulkan and CapFrameX frametime JSONs")
    ap.add_argument("files", nargs="+", type=pathlib.Path)
    ap.add_argument("--out", type=pathlib.Path, default=None, help="Optional PNG output path")
    ap.add_argument("--metric", choices=["present", "display"], default="present")
    ap.add_argument("--top", type=int, default=10, help="Number of worst frames to print")
    args = ap.parse_args()

    traces = [load_trace(p) for p in args.files]
    for tr in traces:
        summarize(tr, top_n=args.top)
    if args.out:
        plot_traces(traces, args.out, args.metric)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
