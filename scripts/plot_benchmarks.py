#!/usr/bin/env python3
"""
Generates a 4-panel publication-quality fragmentation & latency analysis figure
from results_workloads.csv and results_timeseries.csv produced by ./benchmark.
"""

import csv
import os
import sys
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

WORKLOAD_CSV = "results_workloads.csv"
TIMESERIES_CSV = "results_timeseries.csv"
OUTPUT_PNG = os.path.join("assets", "fig_fragmentation_analysis.png")

STRATEGY_LABELS = {
    "first_fit": "First-Fit",
    "next_fit": "Next-Fit",
    "best_fit": "Best-Fit",
    "worst_fit": "Worst-Fit",
    "explicit_fit": "Explicit-Fit",
    "segregated_fit": "Segregated-Fit",
    "buddy_system": "Buddy System",
}

STRATEGY_COLORS = {
    "first_fit": "#60a5fa",
    "next_fit": "#38bdf8",
    "best_fit": "#34d399",
    "worst_fit": "#f87171",
    "explicit_fit": "#fbbf24",
    "segregated_fit": "#a78bfa",
    "buddy_system": "#f472b6",
}

STRATEGY_ORDER = [
    "first_fit",
    "next_fit",
    "best_fit",
    "worst_fit",
    "explicit_fit",
    "segregated_fit",
    "buddy_system",
]

WORKLOAD_ORDER = ["uniform", "pareto", "sawtooth"]
WORKLOAD_TITLES = {
    "uniform": "Uniform (1B-8KB)",
    "pareto": "Pareto (85% <128B)",
    "sawtooth": "Sawtooth Burst",
}


def load_workloads(path):
    rows = defaultdict(dict)
    with open(path, newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            w = row["workload"]
            s = row["strategy"]
            rows[w][s] = {
                "ns_per_op": float(row["ns_per_op"]),
                "success_rate": float(row["success_rate"]) * 100.0,
                "peak_ext": float(row["peak_external_fragmentation"]) * 100.0,
                "avg_ext": float(row["avg_external_fragmentation"]) * 100.0,
                "peak_int": float(row["peak_internal_fragmentation"]) * 100.0,
                "avg_int": float(row["avg_internal_fragmentation"]) * 100.0,
            }
    return rows


def load_timeseries(path):
    series = defaultdict(lambda: defaultdict(list))
    with open(path, newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            w = row["workload"]
            s = row["strategy"]
            series[w][s].append(
                (
                    int(row["step"]) / 1000.0,
                    float(row["ext_frag"]) * 100.0,
                    float(row["int_frag"]) * 100.0,
                )
            )
    return series


def main():
    if not os.path.exists(WORKLOAD_CSV) or not os.path.exists(TIMESERIES_CSV):
        print(f"Missing {WORKLOAD_CSV} or {TIMESERIES_CSV}. Run `make bench` first.", file=sys.stderr)
        return 1

    data = load_workloads(WORKLOAD_CSV)
    ts = load_timeseries(TIMESERIES_CSV)

    plt.rcParams.update({
        "figure.facecolor": "#0f172a",
        "axes.facecolor": "#1e293b",
        "axes.edgecolor": "#475569",
        "axes.labelcolor": "#e2e8f0",
        "text.color": "#f8fafc",
        "xtick.color": "#cbd5e1",
        "ytick.color": "#cbd5e1",
        "grid.color": "#334155",
        "font.size": 10,
    })

    fig, axes = plt.subplots(2, 2, figsize=(15, 9.5), dpi=160)
    fig.suptitle(
        "Custom C11 Heap Allocator — Multi-Workload Speed & Fragmentation Analysis (300,000 Ops / 1 MiB Arena)",
        fontsize=14,
        fontweight="bold",
        y=0.97,
    )

    # Panel 1: Latency (ns/op) across workloads (log scale makes fast vs slow crystal clear)
    ax = axes[0, 0]
    width = 0.25
    x_pos = list(range(len(STRATEGY_ORDER)))
    w_colors = {"uniform": "#38bdf8", "pareto": "#a78bfa", "sawtooth": "#34d399"}
    for wi, w in enumerate(WORKLOAD_ORDER):
        vals = [data[w][s]["ns_per_op"] for s in STRATEGY_ORDER]
        offsets = [x + (wi - 1) * width for x in x_pos]
        bars = ax.bar(offsets, vals, width=width, label=WORKLOAD_TITLES[w], color=w_colors[w], alpha=0.9)
        if w == "uniform":
            for b, v in zip(bars, vals):
                ax.text(
                    b.get_x() + b.get_width() / 2.0,
                    v * 1.06,
                    f"{v:.0f}",
                    ha="center",
                    va="bottom",
                    fontsize=7.5,
                    color="#e2e8f0",
                )
    ax.set_yscale("log")
    ax.set_title("A. Allocation/Free Latency by Strategy & Workload (Lower is Faster)", fontweight="bold")
    ax.set_ylabel("Latency (ns / operation, log scale)")
    ax.set_xticks(x_pos)
    ax.set_xticklabels([STRATEGY_LABELS[s] for s in STRATEGY_ORDER], rotation=20, ha="right")
    ax.grid(True, axis="y", linestyle="--", alpha=0.5)
    ax.legend(framealpha=0.25, loc="upper right")

    # Panel 2: Allocation Success Rate (%) across workloads
    ax = axes[0, 1]
    for wi, w in enumerate(WORKLOAD_ORDER):
        vals = [data[w][s]["success_rate"] for s in STRATEGY_ORDER]
        offsets = [x + (wi - 1) * width for x in x_pos]
        ax.bar(offsets, vals, width=width, label=WORKLOAD_TITLES[w], color=w_colors[w], alpha=0.9)
    ax.set_title("B. Allocation Success Rate under Pressure (Higher is Better)", fontweight="bold")
    ax.set_ylabel("Successful Allocations (%)")
    ax.set_ylim(45, 103)
    ax.set_xticks(x_pos)
    ax.set_xticklabels([STRATEGY_LABELS[s] for s in STRATEGY_ORDER], rotation=20, ha="right")
    ax.grid(True, axis="y", linestyle="--", alpha=0.5)
    ax.legend(framealpha=0.25, loc="lower left")

    # Panel 3: Time-series External Fragmentation on Sawtooth Burst workload (rolling smoothed)
    ax = axes[1, 0]
    highlight = ["first_fit", "best_fit", "worst_fit", "segregated_fit", "buddy_system"]
    for s in highlight:
        pts = ts["sawtooth"].get(s, [])
        if not pts:
            continue
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        # 5-point moving average for clean trend visibility
        smooth = [
            sum(ys[max(0, i - 2): min(len(ys), i + 3)]) / len(ys[max(0, i - 2): min(len(ys), i + 3)])
            for i in range(len(ys))
        ]
        ax.plot(xs, smooth, label=STRATEGY_LABELS[s], color=STRATEGY_COLORS[s], linewidth=1.8)
    ax.set_title("C. External Fragmentation Trajectory (Sawtooth Burst Workload)", fontweight="bold")
    ax.set_xlabel("Operations (thousands)")
    ax.set_ylabel("External Fragmentation (%)")
    ax.grid(True, linestyle="--", alpha=0.5)
    ax.legend(framealpha=0.25, ncol=2, fontsize=8.5)

    # Panel 4: Mean Internal vs External Fragmentation Trade-off (Uniform + Pareto comparison)
    ax = axes[1, 1]
    avg_ext_vals = [data["uniform"][s]["avg_ext"] for s in STRATEGY_ORDER]
    avg_int_vals = [data["uniform"][s]["avg_int"] for s in STRATEGY_ORDER]
    b1 = ax.bar([x - 0.18 for x in x_pos], avg_ext_vals, width=0.35, label="Mean External Frag. (%)", color="#38bdf8")
    b2 = ax.bar([x + 0.18 for x in x_pos], avg_int_vals, width=0.35, label="Mean Internal Frag. (%)", color="#fb923c")
    for b, v in zip(b2, avg_int_vals):
        ax.text(
            b.get_x() + b.get_width() / 2.0,
            v + 1.2,
            f"{v:.1f}%",
            ha="center",
            va="bottom",
            fontsize=8,
            color="#fdba74",
        )
    ax.set_title("D. External vs. Internal Fragmentation Trade-Off (Uniform Workload)", fontweight="bold")
    ax.set_ylabel("Fragmentation (%)")
    ax.set_ylim(0, 105)
    ax.set_xticks(x_pos)
    ax.set_xticklabels([STRATEGY_LABELS[s] for s in STRATEGY_ORDER], rotation=20, ha="right")
    ax.grid(True, axis="y", linestyle="--", alpha=0.5)
    ax.legend(framealpha=0.25, loc="upper left")

    plt.tight_layout(rect=[0, 0.01, 1, 0.94])
    os.makedirs(os.path.dirname(OUTPUT_PNG), exist_ok=True)
    plt.savefig(OUTPUT_PNG)
    print(f"Saved multi-panel analysis figure to {OUTPUT_PNG}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
