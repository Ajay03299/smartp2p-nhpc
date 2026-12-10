#!/usr/bin/env python3
"""
paper_figs.py - the results figure of the 2-page report (Fig. 2), drawn from
the same raw cluster file as analyze.py, in print size and a Times-like font.

    python3 analysis/paper_figs.py results/results_final_2026-11-25.txt out/fig2_results.pdf
"""
import os
import statistics as st
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze as A  # noqa: E402  (parsing, cost model and medians are reused, not re-implemented)
import matplotlib.pyplot as plt  # noqa: E402

INK, INK2, GRID = "#111111", "#4a4946", "#dcdbd6"
BLUE, ORANGE, GREEN, AMBER, GRAY = A.C1, A.C2, A.C3, A.C4, A.REF

plt.rcParams.update({
    "font.family": "Liberation Serif", "font.size": 7, "axes.titlesize": 7.5, "axes.titleweight": "bold",
    "axes.labelsize": 7, "xtick.labelsize": 6.5, "ytick.labelsize": 6.5, "legend.fontsize": 6,
    "figure.facecolor": "white", "axes.facecolor": "white", "savefig.facecolor": "white",
    "axes.edgecolor": "#9a9993", "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
    "text.color": INK, "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.5, "axes.axisbelow": True,
    "axes.spines.top": False, "axes.spines.right": False, "legend.frameon": False,
    "lines.linewidth": 1.2, "lines.markersize": 3.2, "pdf.fonttype": 42,
    "xtick.major.size": 2, "ytick.major.size": 2, "axes.linewidth": 0.6,
})


def size_axis(ax, lo, hi):
    ticks = [1 << k for k in range(10, 23, 2) if lo <= (1 << k) <= hi]
    ax.set_xscale("log", base=2)
    ax.set_xticks(ticks)
    ax.set_xticklabels([A.size_label(t) for t in ticks])
    ax.minorticks_off()


def panel_crossover(ax, lat, models):
    for buf, label, color, mk in [("reuse", "registered", BLUE, "o"), ("fresh", "fresh", ORANGE, "s")]:
        e, r = lat[("eager", buf)], lat[("write", buf)]
        xs = sorted(n for n in e if n in r and n >= 16384)
        ax.plot(xs, [r[n][0] / e[n][0] for n in xs], "-", color=color, marker=mk, label=f"{label} buffer")
        m = models["RDMA-Write rendezvous, " + ("registered" if buf == "reuse" else "fresh")]
        grid = [int(x) for x in np.geomspace(16384, 4194304, 200)]
        ax.plot(grid, [(m["alpha"] + m["slope"] * n) / A.eager_model(models, n) for n in grid], ":",
                color=color, linewidth=1.1)
    ax.axhline(1.0, color=INK2, linewidth=0.7)
    ax.text(4.1e6, 1.14, "eager faster", ha="right", va="bottom", fontsize=5.8, color=INK2)
    ax.text(4.1e6, 0.62, "rendezvous\nfaster", ha="right", va="bottom", fontsize=5.8, color=INK2, linespacing=0.9)
    ax.text(4.1e6, 1.62, "dotted: cost model", ha="right", va="bottom", fontsize=5.8, color=INK2)
    size_axis(ax, 16384, 4194304)
    ax.set_ylim(0.6, 2.0)
    ax.set_xlabel("Message size")
    ax.set_ylabel("Rendezvous ÷ eager time")
    ax.legend(loc="upper right", handlelength=1.6, borderaxespad=0.1)


def panel_overlap(ax, d):
    med = A.overlap_medians(d)
    sizes = sorted({k[1] for k in med})
    for v, label, color, mk in [("read", "RDMA-Read", BLUE, "o"), ("write+poll", "Write + polling", GREEN, "^"),
                                ("eager", "eager", AMBER, "D"), ("write", "RDMA-Write", ORANGE, "s")]:
        ax.plot(sizes, [med[(v, s)] for s in sizes], "-", color=color, marker=mk, label=label)
    size_axis(ax, 65536, 4194304)
    ax.set_ylim(-4, 105)
    ax.set_xlabel("Message size")
    ax.set_ylabel("Sender overlap (%)")
    ax.legend(loc="center right", bbox_to_anchor=(1.0, 0.28), handlelength=1.4, borderaxespad=0.1, labelspacing=0.25)


def panel_workloads(ax, d):
    pols, norm, worst = A.median_norm(A.workload_runs(d, "adaptive (all rules)"))
    wls = list(norm.keys())
    x = np.arange(len(wls))
    cap = 1.62
    series = [("IntelMPI", "Intel MPI", GRAY, "x"), ("eager", "best threshold (eager)", AMBER, "D"),
              ("learn", "learn", GREEN, "^"), ("adaptive", "adaptive", BLUE, "o")]
    for k, (p, label, color, mk) in enumerate(series):
        j = pols.index(p)
        ys = [norm[w][j] for w in wls]
        off = (k - 1.5) * 0.16
        ax.plot(x + off, [min(y, cap) for y in ys], linestyle="none", marker=mk, color=color, label=label,
                markersize=3.4 if mk != "x" else 3.8, markeredgewidth=0.9 if mk == "x" else 0.4)
        for xi, y in zip(x, ys):
            if y > cap:
                ax.annotate(f"{y:.2f}", (xi + off, cap), xytext=(0, 2.5), textcoords="offset points",
                            ha="center", fontsize=5.5, color=INK2)
    ax.axhline(1.0, color=INK2, linewidth=0.7)
    ax.set_xticks(x)
    ax.set_xticklabels([w.split()[0][1:] for w in wls])
    ax.set_ylim(0.85, 2.02)
    ax.set_xlabel("Workload (W1–W8)")
    ax.set_ylabel("Time ÷ best fixed policy")
    ax.grid(axis="x", visible=False)
    ax.legend(loc="upper left", ncol=2, handlelength=1.0, columnspacing=0.6, borderaxespad=0.1, handletextpad=0.3,
              labelspacing=0.25)


def panel_ablation(ax, d):
    full = A.median_norm(A.workload_runs(d, "adaptive (all rules)"))
    rows = [("second use", "ablation: no register-on-second-use rule", "W4"),
            ("burst", "ablation: no burst rule", "W5"),
            ("receiver behind", "ablation: no receiver-is-behind rule", "W8")]
    y = np.arange(len(rows))
    on, off = [], []
    for _, title, wl in rows:
        pols, norm, _ = full
        key = next(k for k in norm if k.startswith(wl + " "))
        on.append(norm[key][pols.index("adaptive")])
        p2, n2, _ = A.median_norm(A.workload_runs(d, title))
        off.append(n2[key][p2.index("adaptive")])
    h = 0.36
    ax.barh(y - h / 2, on, height=h, color=BLUE, label="rule on")
    ax.barh(y + h / 2, off, height=h, color="#9fc3ee", label="rule off")
    for yi, a, b in zip(y, on, off):
        ax.text(a + 0.006, yi - h / 2, f"{a:.2f}", va="center", fontsize=5.8)
        ax.text(b + 0.006, yi + h / 2, f"{b:.2f}", va="center", fontsize=5.8)
    ax.set_yticks(y)
    ax.set_yticklabels([f"{r[0]}\n({r[2]})" for r in rows])
    ax.invert_yaxis()
    ax.set_xlim(0.95, 1.47)
    ax.axvline(1.0, color=INK2, linewidth=0.7)
    ax.set_xlabel("Adaptive ÷ best fixed policy")
    ax.grid(axis="y", visible=False)
    ax.legend(loc="lower right", handlelength=1.0, borderaxespad=0.1)
    return on, off


def main():
    src, out = sys.argv[1], sys.argv[2]
    d = A.parse(src)
    lat = A.lat_table(d)
    models = A.fit_models(lat)
    fig, axs = plt.subplots(1, 4, figsize=(7.16, 1.66), gridspec_kw={"width_ratios": [1.05, 1.0, 1.1, 0.95]})
    panel_crossover(axs[0], lat, models)
    panel_overlap(axs[1], d)
    panel_workloads(axs[2], d)
    on, off = panel_ablation(axs[3], d)
    for ax, tag in zip(axs, "abcd"):
        ax.set_title(f"({tag})", loc="left", x=-0.02, pad=3)
    fig.tight_layout(pad=0.25, w_pad=0.9)
    fig.savefig(out)
    fig.savefig(os.path.splitext(out)[0] + ".png", dpi=220)
    print("wrote", out, "| ablation on/off:", [f"{a:.3f}/{b:.3f}" for a, b in zip(on, off)])


if __name__ == "__main__":
    main()
