#!/usr/bin/env python3
"""
analyze.py - turn the final campaign output into the report's tables and figures.

    python3 analysis/analyze.py results_final.txt [output_dir]

Reads the single file written by final_job.sh and produces, in output_dir
(default: analysis_out next to the input):

    summary.md                 every number used in the report, as tables
    fig1_latency.png           one-way latency vs size, reused and fresh buffers
    fig2_floor.png             what the registration cache did to the rendezvous floor
    fig3_crossover.png         rendezvous / eager time ratio: measured vs cost model
    fig4_overlap.png           sender-side overlap, Sur et al. reproduction
    fig5_workloads.png         every policy on every workload, relative to the oracle
    fig6_worstcase.png         worst case over all workloads: adaptive, ablations, references
    fig7_model_fit.png         cost-model lines over the measured points
    fig8_learning_curve.png    learning switch: does it get better with experience?
    fig9_decisions.png         learning switch: what it chose, message by message

Cost model (Hockney / alpha-beta, Session 6 slides): T(n) = alpha + n / beta,
fitted by least squares on the power-of-two sizes of each regime and checked on
the 3*2^k sizes, which the fit never saw.
"""
import os
import re
import statistics as st
import sys

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

# ---------------------------------------------------------------- look & feel
SURFACE = "#fcfcfb"
INK = "#0b0b0b"
INK2 = "#52514e"
GRID = "#e4e3df"
C1, C2, C3, C4 = "#2a78d6", "#eb6834", "#1baf7a", "#eda100"   # categorical slots 1-4, fixed order
REF = "#8a8984"                                               # neutral reference (Intel MPI)
SEQ = ["#cde2fb", "#9ec5f4", "#6da7ec", "#3987e5", "#256abf", "#184f95", "#0d366b"]

plt.rcParams.update({
    "figure.facecolor": SURFACE, "axes.facecolor": SURFACE, "savefig.facecolor": SURFACE,
    "axes.edgecolor": GRID, "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
    "text.color": INK, "font.size": 11, "axes.titlesize": 13, "axes.titleweight": "bold",
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.8, "axes.axisbelow": True,
    "legend.frameon": False, "lines.linewidth": 2.0, "lines.markersize": 5,
    "axes.spines.top": False, "axes.spines.right": False,
})


def size_label(n):
    if n >= 1 << 20:
        return f"{n // (1 << 20)}M" if n % (1 << 20) == 0 else f"{n / (1 << 20):.1f}M"
    if n >= 1024:
        return f"{n // 1024}K"
    return f"{n}B"


def set_size_axis(ax, lo=1, hi=4 << 20):
    ticks = [1 << k for k in range(0, 23, 2) if lo <= (1 << k) <= hi]
    ax.set_xscale("log", base=2)
    ax.set_xticks(ticks)
    ax.set_xticklabels([size_label(t) for t in ticks])
    ax.set_xlabel("message size")


# ---------------------------------------------------------------- parsing
def parse(path):
    d = {"bench": {}, "overlap": [], "workload": [], "verify": [], "stale": [], "calib_rows": [],
         "nodes": [], "started": "", "finished": "", "learn_test": [], "trace": {}, "curve": {}}
    sec = None
    hdr = 0
    for raw in open(path, errors="replace"):
        line = raw.rstrip("\n")
        if line.startswith("started:"):
            d["started"] = line[8:].strip()
        if line.startswith("finished:"):
            d["finished"] = line[9:].strip()
        if re.match(r"^compute\d+", line):
            d["nodes"].append(line.strip())
        m = re.match(r"^=== (\S+) (reuse|fresh) round (\d+)", line)
        if m:
            sec = ("bench", m.group(1), m.group(2), int(m.group(3)))
            continue
        m = re.match(r"^=== OVERLAP round (\d+)", line)
        if m:
            sec = ("overlap", int(m.group(1)))
            continue
        m = re.match(r"^=== WORKLOAD (.*?) ===", line)
        if m:
            sec = ("workload",)
            d["workload"].append({"title": m.group(1), "rows": {}, "norm": {}, "pols": [], "worst": None,
                                  "stats": "", "config": ""})
            hdr = 0
            continue
        if line.startswith("=== LEARN UNIT TEST"):
            sec = ("learntest",)
            continue
        if line.startswith("=== "):
            sec = ("other", line)
            continue
        if sec and sec[0] == "learntest":
            if line.strip():
                d["learn_test"].append(line.rstrip())
            continue
        if line.startswith("RESULT:"):
            d["verify"].append(line)
        if "verdict:" in line:
            d["stale"].append(line.strip())
        if sec is None:
            continue
        p = line.split()
        if sec[0] == "bench":
            if len(p) == 3 and p[0].isdigit():
                d["bench"].setdefault((sec[1], sec[2]), {}).setdefault(int(p[0]), []).append(
                    (float(p[1]), float(p[2])))
        elif sec[0] == "overlap":
            if len(p) == 6 and p[5].endswith("%") and p[1].isdigit():
                d["overlap"].append({"round": sec[1], "variant": p[0], "size": int(p[1]), "pure": float(p[2]),
                                     "total": float(p[4]), "overlap": float(p[5][:-1])})
        elif sec[0] == "workload":
            w = d["workload"][-1]
            if line.startswith("# smartp2p:"):
                w["config"] = line
            if line.startswith("# stats[adaptive"):
                w["stats"] = line
            if line.startswith("# stats[learn"):
                w["lstats"] = line
            if line.startswith("T ") and len(p) == 10:
                # T <policy>:<Wn> i len reused burst behind proto reason cost_us
                d["trace"].setdefault(p[1], []).append({"i": int(p[2]), "len": int(p[3]), "reused": int(p[4]),
                                                       "proto": p[7], "reason": p[8], "cost": float(p[9])})
                continue
            if line.startswith("CURVE "):
                d["curve"].setdefault(p[1], []).append([float(v) for v in p[2:]])
                continue
            if line.startswith("workload"):
                hdr += 1
                if hdr == 2:
                    w["pols"] = p[1:]
                continue
            m = re.match(r"^(W\d) (\S+)\s+(.*)$", line)
            if m:
                key = f"{m.group(1)} {m.group(2)}"
                vals = m.group(3).split()
                if hdr == 1:
                    w["rows"][key] = vals
                elif hdr == 2:
                    w["norm"][key] = [float(v.rstrip("x")) for v in vals]
            if line.startswith("WORST CASE"):
                w["worst"] = [float(v.rstrip("x")) for v in p[2:]]
    return d


def lat_table(d):
    """(proto, buf) -> {size: (median of per-run medians, min of per-run mins, rounds)}"""
    out = {}
    for key, bysize in d["bench"].items():
        out[key] = {n: (st.median(v[0] for v in vals), min(v[1] for v in vals), len(vals))
                    for n, vals in bysize.items()}
    return out


# ---------------------------------------------------------------- cost model
def fit_line(ns, ts):
    ns = np.asarray(ns, float)
    ts = np.asarray(ts, float)
    A = np.vstack([np.ones_like(ns), ns]).T
    (a, b), *_ = np.linalg.lstsq(A, ts, rcond=None)
    pred = a + b * ns
    ss_res = float(np.sum((ts - pred) ** 2))
    ss_tot = float(np.sum((ts - ts.mean()) ** 2)) or 1e-12
    return a, b, 1 - ss_res / ss_tot


def is_pow2(n):
    return n & (n - 1) == 0


REGIMES = [   # name, proto, buffers, lo, hi
    ("eager, one slot (<=128 KB)", "eager", "reuse", 16384, 131072),
    ("eager, chunked (>=256 KB)", "eager", "reuse", 262144, 4194304),
    ("RDMA-Write rendezvous, registered", "write", "reuse", 16384, 4194304),
    ("RDMA-Read rendezvous, registered", "read", "reuse", 16384, 4194304),
    ("RDMA-Write rendezvous, fresh", "write", "fresh", 16384, 4194304),
    ("RDMA-Read rendezvous, fresh", "read", "fresh", 16384, 4194304),
    ("Intel MPI, <=384 KB", "mpi", "reuse", 16384, 393216),
    ("Intel MPI, >=512 KB", "mpi", "reuse", 524288, 4194304),
]


def fit_models(lat):
    models = {}
    for name, proto, buf, lo, hi in REGIMES:
        t = lat.get((proto, buf))
        if not t:
            continue
        train = sorted(n for n in t if lo <= n <= hi and is_pow2(n))
        test = sorted(n for n in t if lo <= n <= hi and not is_pow2(n))
        if len(train) < 2:
            continue
        a, b, r2 = fit_line(train, [t[n][0] for n in train])
        errs = [abs((a + b * n) - t[n][0]) / t[n][0] * 100 for n in test]
        models[name] = {"proto": proto, "buf": buf, "lo": lo, "hi": hi, "alpha": a, "slope": b,
                        "gbps": (1.0 / b) / 1000.0 if b > 0 else float("nan"), "r2": r2,
                        "test_n": len(test), "test_err_max": max(errs) if errs else float("nan"),
                        "test_err_mean": st.mean(errs) if errs else float("nan")}
    return models


def eager_model(models, n):
    one, chunk = models.get("eager, one slot (<=128 KB)"), models.get("eager, chunked (>=256 KB)")
    m = one if n <= 131072 else chunk
    if m is None:
        m = one or chunk
    return m["alpha"] + m["slope"] * n


def crossings(xs, d):
    """sizes where d changes sign, linearly interpolated, with direction"""
    out = []
    for i in range(1, len(xs)):
        if d[i - 1] == 0 or (d[i - 1] > 0) != (d[i] > 0):
            f = d[i - 1] / (d[i - 1] - d[i]) if d[i - 1] != d[i] else 0
            x = xs[i - 1] + f * (xs[i] - xs[i - 1])
            out.append((x, "rendezvous starts winning" if d[i] < 0 else "eager wins again"))
    return out


def measured_crossings(lat, buf, rproto="write"):
    e, r = lat.get(("eager", buf)), lat.get((rproto, buf))
    if not e or not r:
        return []
    xs = sorted(n for n in e if n in r and n >= 8192)
    return crossings(xs, [r[n][0] - e[n][0] for n in xs])


def predicted_crossings(models, buf, rproto="write"):
    key = f"RDMA-{'Write' if rproto == 'write' else 'Read'} rendezvous, {'registered' if buf == 'reuse' else 'fresh'}"
    m = models.get(key)
    if not m or "eager, one slot (<=128 KB)" not in models:
        return []
    xs = [int(x) for x in np.geomspace(16384, 4194304, 400)]
    return crossings(xs, [(m["alpha"] + m["slope"] * n) - eager_model(models, n) for n in xs])


# ---------------------------------------------------------------- figures
def fig_latency(lat, out):
    fig, axes = plt.subplots(1, 2, figsize=(13, 5.2), sharey=True)
    series = [("mpi", "Intel MPI", REF, "--"), ("eager", "eager", C1, "-"),
              ("write", "rendezvous (RDMA-Write)", C2, "-"), ("adaptive", "adaptive (table + rules)", C3, "-"),
              ("learn", "learn (learning switch)", C4, "-")]
    for ax, buf, title in zip(axes, ["reuse", "fresh"], ["Same buffer every time (registered)",
                                                         "New buffer every time (fresh)"]):
        for proto, label, color, ls in series:
            t = lat.get((proto, buf))
            if not t:
                continue
            xs = sorted(t)
            ax.plot(xs, [t[n][0] for n in xs], ls, color=color, label=label, marker="o", markersize=3.5)
        set_size_axis(ax)
        ax.set_yscale("log")
        ax.set_title(title, loc="left")
    axes[0].set_ylabel("one-way latency (µs, log scale)")
    axes[0].legend(loc="upper left")
    fig.suptitle("Latency: Intel MPI, our protocols, and the two switches", x=0.01, ha="left", fontsize=14,
                 fontweight="bold")
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def fig_floor(lat, out, a3_floor=27.0):
    def at(proto, buf, n=1):
        t = lat.get((proto, buf), {})
        return t[n][0] if n in t else None
    rows = [("Rendezvous, no cache\n(Assignment 3)", a3_floor, REF),
            ("Rendezvous, fresh buffer\n(registration paid)", at("write", "fresh"), C2),
            ("RDMA-Write rendezvous,\nregistered (cache hit)", at("write", "reuse"), C1),
            ("RDMA-Read rendezvous,\nregistered (cache hit)", at("read", "reuse"), C1),
            ("Eager\n(for reference)", at("eager", "reuse"), REF),
            ("Intel MPI\n(for reference)", at("mpi", "reuse"), REF)]
    rows = [r for r in rows if r[1] is not None]
    fig, ax = plt.subplots(figsize=(11, 5))
    ys = range(len(rows))
    ax.barh(list(ys), [r[1] for r in rows], color=[r[2] for r in rows], height=0.6)
    for y, r in zip(ys, rows):
        ax.text(r[1] + 0.4, y, f"{r[1]:.1f} µs", va="center", color=INK, fontsize=11)
    ax.set_yticks(list(ys))
    ax.set_yticklabels([r[0] for r in rows])
    ax.invert_yaxis()
    ax.set_xlabel("one-way latency of a 1-byte message (µs)")
    ax.grid(axis="y", visible=False)
    ax.set_title("The registration cache cut the rendezvous floor", loc="left")
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def fig_crossover(lat, models, out):
    fig, ax = plt.subplots(figsize=(11, 5.2))
    for buf, label, color in [("reuse", "registered buffer", C1), ("fresh", "fresh buffer", C2)]:
        e, r = lat.get(("eager", buf)), lat.get(("write", buf))
        if not e or not r:
            continue
        xs = sorted(n for n in e if n in r and n >= 4096)
        ax.plot(xs, [r[n][0] / e[n][0] for n in xs], "-", color=color, marker="o", markersize=4,
                label=f"{label}: measured")
        key = "RDMA-Write rendezvous, " + ("registered" if buf == "reuse" else "fresh")
        if key in models:
            grid = [int(x) for x in np.geomspace(16384, 4194304, 200)]
            m = models[key]
            ax.plot(grid, [(m["alpha"] + m["slope"] * n) / eager_model(models, n) for n in grid], ":",
                    color=color, linewidth=2, label=f"{label}: cost model")
    ax.axhline(1.0, color=INK2, linewidth=1)
    ax.text(4194304, 0.55, "below 1.0: rendezvous is faster", color=INK2, fontsize=10, ha="right")
    ax.text(4194304, 1.80, "above 1.0: eager is faster", color=INK2, fontsize=10, ha="right")
    set_size_axis(ax, 4096)
    ax.set_ylim(0.5, 2.0)
    ax.set_ylabel("rendezvous time / eager time")
    ax.legend(loc="upper center", ncol=2, bbox_to_anchor=(0.42, 1.0))
    ax.set_title("Same size, different winner: it depends on whether the buffer is registered", loc="left")
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def overlap_medians(d):
    agg = {}
    for r in d["overlap"]:
        agg.setdefault((r["variant"], r["size"]), []).append(r["overlap"])
    return {k: st.median(v) for k, v in agg.items()}


def fig_overlap(d, out):
    med = overlap_medians(d)
    if not med:
        return
    sizes = sorted({k[1] for k in med})
    variants = [("eager", "eager", C1), ("write", "RDMA-Write", C2),
                ("write+poll", "RDMA-Write + polling", C3), ("read", "RDMA-Read", C4)]
    fig, ax = plt.subplots(figsize=(11, 5.2))
    w = 0.2
    for i, (v, label, color) in enumerate(variants):
        xs = [j + (i - 1.5) * w for j in range(len(sizes))]
        vals = [med.get((v, s), 0) for s in sizes]
        ax.bar(xs, vals, width=w - 0.02, color=color, label=label)
        for x, val in zip(xs, vals):
            ax.text(x, val + 1.5, f"{val:.0f}", ha="center", fontsize=9, color=INK)
    ax.set_xticks(range(len(sizes)))
    ax.set_xticklabels([size_label(s) for s in sizes])
    ax.set_xlabel("message size")
    ax.set_ylabel("sender-side overlap (%)")
    ax.set_ylim(0, 112)
    ax.grid(axis="x", visible=False)
    ax.legend(loc="upper center", ncol=4, bbox_to_anchor=(0.5, 1.0))
    ax.set_title("Can the sender compute while the message moves? (reproducing Sur et al.)", loc="left")
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def workload_runs(d, prefix):
    return [w for w in d["workload"] if w["title"].startswith(prefix) and w["norm"]]


def median_norm(runs):
    if not runs:
        return None, None, None
    pols = runs[0]["pols"]
    wls = list(runs[0]["norm"].keys())
    norm = {wl: [st.median(r["norm"][wl][k] for r in runs) for k in range(len(pols))] for wl in wls}
    worst = [st.median(r["worst"][k] for r in runs) for k in range(len(pols))]
    return pols, norm, worst


def fig_workloads(d, out):
    pols, norm, worst = median_norm(workload_runs(d, "adaptive (all rules)"))
    if not pols:
        return
    wls = list(norm.keys())
    M = np.array([norm[w] for w in wls] + [worst])
    labels_y = wls + ["WORST CASE"]
    fig, ax = plt.subplots(figsize=(13, 6.2))
    vmax = 3.0
    from matplotlib.colors import LinearSegmentedColormap
    cmap = LinearSegmentedColormap.from_list("seq", SEQ)
    ax.imshow(np.clip(M, 1.0, vmax), cmap=cmap, vmin=1.0, vmax=vmax, aspect="auto")
    for i in range(M.shape[0]):
        for j in range(M.shape[1]):
            v = M[i, j]
            dark = (min(v, vmax) - 1.0) / (vmax - 1.0) > 0.45
            ax.text(j, i, f"{v:.2f}", ha="center", va="center", fontsize=10,
                    color="white" if dark else INK,
                    fontweight="bold" if pols[j] in ("adaptive", "learn") else "normal")
    ax.set_xticks(range(len(pols)))
    ax.set_xticklabels(pols)
    ax.set_yticks(range(len(labels_y)))
    ax.set_yticklabels(labels_y)
    ax.grid(False)
    ax.axhline(len(wls) - 0.5, color=SURFACE, linewidth=4)
    for name in ("adaptive", "learn"):
        if name in pols:
            j = pols.index(name)
            ax.add_patch(plt.Rectangle((j - 0.5, -0.5), 1, M.shape[0], fill=False, edgecolor=INK, linewidth=2))
    ax.set_title("Time relative to the best fixed choice for each workload (1.00 = as good as the oracle; lower is better)",
                 loc="left", fontsize=12)
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def fig_worstcase(d, out):
    pols, _, worst = median_norm(workload_runs(d, "adaptive (all rules)"))
    if not pols:
        return
    rows = [("adaptive (table + rules)", worst[pols.index("adaptive")], C1)]
    if "learn" in pols:
        rows.append(("learn (learning switch, no rules)", worst[pols.index("learn")], C4))
    for title, label in [("ablation: no receiver-is-behind rule", "without 'receiver is behind'"),
                         ("ablation: no register-on-second-use rule", "without 'register on 2nd use'"),
                         ("ablation: no burst rule", "without 'burst'"),
                         ("variant: RDMA-Read rendezvous", "adaptive with RDMA-Read")]:
        runs = workload_runs(d, title)
        if runs and "adaptive" in runs[0]["pols"]:
            rows.append((label, st.median(r["worst"][runs[0]["pols"].index("adaptive")] for r in runs), "#86b6ef"))
    fixed = [(p, worst[k]) for k, p in enumerate(pols) if p not in ("adaptive", "learn", "IntelMPI")]
    bestp, bestv = min(fixed, key=lambda t: t[1])
    rows.append((f"best fixed threshold ({bestp})", bestv, REF))
    for p, label in [("rndv", "always rendezvous"), ("eager", "always eager")]:
        if p in pols:
            rows.append((label, worst[pols.index(p)], REF))
    if "IntelMPI" in pols:
        rows.append(("Intel MPI", worst[pols.index("IntelMPI")], REF))
    fig, ax = plt.subplots(figsize=(11, 5.6))
    ys = list(range(len(rows)))
    ax.barh(ys, [r[1] for r in rows], color=[r[2] for r in rows], height=0.62)
    for y, r in zip(ys, rows):
        ax.text(r[1] + 0.02, y, f"{r[1]:.2f}×", va="center", fontsize=11, color=INK)
    ax.axvline(1.0, color=INK2, linewidth=1)
    ax.set_yticks(ys)
    ax.set_yticklabels([r[0] for r in rows])
    ax.invert_yaxis()
    ax.set_xlim(0.9, max(r[1] for r in rows) * 1.15)
    ax.set_xlabel("worst case over all workloads (× the best fixed choice for each workload; lower is better)")
    ax.grid(axis="y", visible=False)
    ax.set_title("No single fixed threshold is good everywhere", loc="left")
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def fig_model(lat, models, out):
    fig, ax = plt.subplots(figsize=(11, 5.4))
    pts = [("eager", "reuse", "eager", C1), ("write", "reuse", "RDMA-Write, registered", C2),
           ("write", "fresh", "RDMA-Write, fresh", C3)]
    for proto, buf, label, color in pts:
        t = lat.get((proto, buf))
        if not t:
            continue
        xs = sorted(n for n in t if n >= 16384)
        ax.plot([n for n in xs if is_pow2(n)], [t[n][0] for n in xs if is_pow2(n)], "o", color=color,
                label=f"{label} (fitted points)")
        ax.plot([n for n in xs if not is_pow2(n)], [t[n][0] for n in xs if not is_pow2(n)], "D", color=color,
                markerfacecolor=SURFACE, markersize=6, label=f"{label} (held-out points)")
    for name, m in models.items():
        if m["proto"] not in ("eager", "write") or (m["proto"] == "eager" and m["buf"] != "reuse"):
            continue
        color = C1 if m["proto"] == "eager" else (C2 if m["buf"] == "reuse" else C3)
        grid = np.geomspace(m["lo"], m["hi"], 50)
        ax.plot(grid, m["alpha"] + m["slope"] * grid, "-", color=color, linewidth=1.5, alpha=0.8)
    set_size_axis(ax, 16384)
    ax.set_xscale("log", base=2)
    ax.set_yscale("log")
    ax.set_ylabel("one-way latency (µs, log scale)")
    ax.legend(fontsize=9, loc="upper left", ncol=1)
    ax.set_title("Cost model T(n) = α + n/β against the measurements", loc="left")
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def curve_medians(d):
    """policy -> median time per pass (ms) over the extra runs"""
    out = {}
    for pol, runs in d["curve"].items():
        n = min(len(r) for r in runs)
        out[pol] = [st.median(r[i] for r in runs) for i in range(n)]
    return out


def fig_learning_curve(d, out):
    cm = curve_medians(d)
    if "oracle" not in cm:
        return
    orc = cm["oracle"]
    fig, ax = plt.subplots(figsize=(10, 5))
    passes = list(range(1, len(orc) + 1))
    for pol, label, color in [("adaptive", "adaptive (table + rules)", C1), ("learn", "learn (learning switch)", C4)]:
        if pol in cm:
            ys = [cm[pol][i] / orc[i] for i in range(len(orc))]
            ax.plot(passes, ys, "-", color=color, marker="o", markersize=8, label=label)
            ax.text(passes[-1] + 0.08, ys[-1], f"{ys[-1]:.2f}×", va="center", fontsize=11, color=INK)
    ax.axhline(1.0, color=INK2, linewidth=1, linestyle="--")
    ax.text(passes[0], 1.0, "  best fixed threshold for that pass", va="bottom", fontsize=10, color=INK2)
    ax.set_xticks(passes)
    ax.set_xlabel("pass over the mixed workload (W3, 300 messages each), nothing forgotten in between")
    ax.set_ylabel("time ÷ best fixed threshold (lower is better)")
    ax.set_xlim(0.7, passes[-1] + 0.6)
    ax.legend(loc="upper right")
    ax.set_title("Does the learning switch get better with experience?", loc="left")
    fig.tight_layout()
    fig.savefig(out, dpi=170)
    plt.close(fig)


def fig_decisions(d, out):
    panels = [("learn:W1", "W1: 100 ping-pongs of 512 KB, same buffer"),
              ("learn:W5", "W5: streams of 128 KB, same buffer")]
    panels = [(k, t) for k, t in panels if d["trace"].get(k)]
    if not panels:
        return
    fig, axes = plt.subplots(len(panels), 1, figsize=(12, 3.4 * len(panels)), squeeze=False)
    for ax, (key, title) in zip(axes[:, 0], panels):
        tr = [t for t in d["trace"][key] if t["cost"] >= 0]
        for proto, color, label in [("eager", C1, "eager"), ("rndv", C2, "rendezvous")]:
            for tried, mk, fill in [(False, "o", color), (True, "D", SURFACE)]:
                pts = [t for t in tr if t["proto"] == proto and (t["reason"] == "explore") == tried]
                if not pts:
                    continue
                ax.scatter([t["i"] for t in pts], [t["cost"] for t in pts], s=34 if tried else 16, marker=mk,
                           facecolors=fill, edgecolors=color, linewidths=1.4, zorder=3 if tried else 2)
        ax.set_yscale("log")
        ax.set_ylabel("cost of the message (µs)")
        ax.set_title(title, loc="left", fontsize=12)
    axes[-1, 0].set_xlabel("message number")
    from matplotlib.lines import Line2D
    handles = [Line2D([], [], marker="o", linestyle="", color=C1, markersize=6, label="eager, chosen as the better one"),
               Line2D([], [], marker="D", linestyle="", markerfacecolor=SURFACE, markeredgecolor=C1, markeredgewidth=1.4,
                      markersize=7, label="eager, trying / re-checking"),
               Line2D([], [], marker="o", linestyle="", color=C2, markersize=6, label="rendezvous, chosen as the better one"),
               Line2D([], [], marker="D", linestyle="", markerfacecolor=SURFACE, markeredgecolor=C2, markeredgewidth=1.4,
                      markersize=7, label="rendezvous, trying / re-checking")]
    fig.suptitle("What the learning switch chose, message by message", x=0.01, ha="left", fontsize=14,
                 fontweight="bold")
    fig.legend(handles=handles, loc="upper left", bbox_to_anchor=(0.01, 0.95), ncol=4, fontsize=10)
    fig.tight_layout(rect=(0, 0, 1, 0.92))
    fig.savefig(out, dpi=170)
    plt.close(fig)


# ---------------------------------------------------------------- summary
def write_summary(d, lat, models, out):
    L = []
    w = L.append
    w("# smartp2p - results summary\n")
    if d["nodes"]:
        w(f"Nodes: {', '.join(sorted(set(d['nodes'])))}. Run: {d['started']} to {d['finished']}.\n")
    w("## Correctness\n")
    for v in d["verify"]:
        w(f"- {v}")
    for v in d["stale"]:
        w(f"- stale-cache demo: {v}")
    w("")

    w("## Latency at key sizes (one-way µs, median of per-round medians)\n")
    keys = [1, 4096, 16384, 65536, 262144, 1048576, 4194304]
    for buf in ("reuse", "fresh"):
        w(f"**Buffers: {buf}**\n")
        w("| size | Intel MPI | eager | RDMA-Write | RDMA-Read | adaptive | learn |")
        w("|---:|---:|---:|---:|---:|---:|---:|")
        for n in keys:
            cells = []
            for proto in ("mpi", "eager", "write", "read", "adaptive", "learn"):
                t = lat.get((proto, buf), {})
                cells.append(f"{t[n][0]:.2f}" if n in t else "-")
            w(f"| {size_label(n)} | " + " | ".join(cells) + " |")
        w("")

    w("## Cost model T(n) = α + n/β\n")
    w("Fitted on power-of-two sizes; checked on the 3·2^k sizes it never saw.\n")
    w("| regime | sizes | α (µs) | β (GB/s) | R² | held-out error (mean / max) |")
    w("|---|---|---:|---:|---:|---:|")
    for name, m in models.items():
        w(f"| {name} | {size_label(m['lo'])}–{size_label(m['hi'])} | {m['alpha']:.2f} | {m['gbps']:.2f} | "
          f"{m['r2']:.4f} | {m['test_err_mean']:.1f}% / {m['test_err_max']:.1f}% |")
    reg = models.get("RDMA-Write rendezvous, registered")
    fre = models.get("RDMA-Write rendezvous, fresh")
    if reg and fre:
        da = fre["alpha"] - reg["alpha"]
        ds = (fre["slope"] - reg["slope"]) * (1 << 20)
        w(f"\nRegistration paid on the critical path (fresh minus registered): about {da:.1f} µs fixed "
          f"+ {ds:.1f} µs per MB.\n")

    w("## Eager vs rendezvous crossover: measured vs predicted by the model\n")
    w("| buffers | measured | predicted by the cost model |")
    w("|---|---|---|")
    for buf in ("reuse", "fresh"):
        meas = "; ".join(f"{d2} at ~{size_label(int(x))}" for x, d2 in measured_crossings(lat, buf)) or "none"
        pred = "; ".join(f"{d2} at ~{size_label(int(x))}" for x, d2 in predicted_crossings(models, buf)) or "none"
        w(f"| {buf} | {meas} | {pred} |")
    w("")

    med = overlap_medians(d)
    if med:
        w("## Sender-side overlap (%, median over rounds)\n")
        sizes = sorted({k[1] for k in med})
        w("| variant | " + " | ".join(size_label(s) for s in sizes) + " |")
        w("|---|" + "---:|" * len(sizes))
        for v in ("eager", "write", "write+poll", "read"):
            w(f"| {v} | " + " | ".join(f"{med.get((v, s), float('nan')):.1f}" for s in sizes) + " |")
        w("")

    runs = workload_runs(d, "adaptive (all rules)")
    pols, norm, worst = median_norm(runs)
    if pols:
        w(f"## Workloads: time ÷ best fixed policy (median of {len(runs)} runs)\n")
        w("| workload | " + " | ".join(pols) + " |")
        w("|---|" + "---:|" * len(pols))
        for wl, vals in norm.items():
            w(f"| {wl} | " + " | ".join(f"{v:.2f}" for v in vals) + " |")
        w("| **WORST CASE** | " + " | ".join(f"**{v:.2f}**" for v in worst) + " |")
        w("")
        w("## Rule ablations (worst case of adaptive over all workloads)\n")
        w("| variant | adaptive worst case | per-workload adaptive/oracle |")
        w("|---|---:|---|")
        for title in ["adaptive (all rules)", "ablation: no receiver-is-behind rule",
                      "ablation: no register-on-second-use rule", "ablation: no burst rule",
                      "variant: RDMA-Read rendezvous"]:
            rr = workload_runs(d, title)
            if not rr:
                continue
            k = rr[0]["pols"].index("adaptive")
            per = ", ".join(f"{wl.split()[0]}={st.median(r['norm'][wl][k] for r in rr):.2f}" for wl in rr[0]["norm"])
            w(f"| {title} | {st.median(r['worst'][k] for r in rr):.2f} | {per} |")
        w("")
        cfgs = sorted({r["config"].split("cached=")[1].split()[0] + " / " + r["config"].split("fresh=")[1].split()[0]
                       for r in d["workload"] if "cached=" in r["config"]})
        if cfgs:
            w("Decision tables learned at startup (sizes 16K…4M; E = eager, R = rendezvous; registered / fresh): "
              + ", ".join(f"`{c}`" for c in cfgs) + "\n")
    if pols and "learn" in pols:
        k = pols.index("learn")
        a = pols.index("adaptive")
        fixed = [(p, worst[j]) for j, p in enumerate(pols) if p not in ("adaptive", "learn", "IntelMPI")]
        bp, bv = min(fixed, key=lambda t: t[1])
        w("## Learning switch (learn) vs hand-written rules (adaptive)\n")
        w(f"Worst case over all workloads: learn **{worst[k]:.2f}×**, adaptive {worst[a]:.2f}×, "
          f"best fixed threshold ({bp}) {bv:.2f}×. Every workload starts from zero knowledge for learn; "
          "adaptive's startup calibration is not counted in the workload times.\n")
        w("| workload | learn | adaptive |")
        w("|---|---:|---:|")
        for wl, vals in norm.items():
            w(f"| {wl} | {vals[k]:.2f} | {vals[a]:.2f} |")
        w("")
        ls = [r.get("lstats", "") for r in runs if r.get("lstats")]
        if ls:
            w(f"Learner counters (last repetition, first run): `{ls[0].lstrip('# ')}`\n")
    cm = curve_medians(d)
    if "oracle" in cm:
        w("## Learning curve: W3 mixed, 5 passes without forgetting (ms, and ÷ best fixed per pass)\n")
        w("| policy | " + " | ".join(f"pass {i + 1}" for i in range(len(cm["oracle"]))) + " |")
        w("|---|" + "---:|" * len(cm["oracle"]))
        for pol in ("adaptive", "learn", "oracle"):
            if pol in cm:
                cells = [f"{v:.2f} ({v / cm['oracle'][i]:.2f}×)" for i, v in enumerate(cm[pol])]
                w(f"| {pol} | " + " | ".join(cells) + " |")
        w("")
    if d["learn_test"]:
        w("## Learning switch unit test (known costs, no network)\n")
        w("```")
        L.extend(d["learn_test"])
        w("```\n")
    open(out, "w").write("\n".join(L) + "\n")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    path = sys.argv[1]
    outdir = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(path)), "analysis_out")
    os.makedirs(outdir, exist_ok=True)
    d = parse(path)
    lat = lat_table(d)
    models = fit_models(lat)
    fig_latency(lat, os.path.join(outdir, "fig1_latency.png"))
    fig_floor(lat, os.path.join(outdir, "fig2_floor.png"))
    fig_crossover(lat, models, os.path.join(outdir, "fig3_crossover.png"))
    fig_overlap(d, os.path.join(outdir, "fig4_overlap.png"))
    fig_workloads(d, os.path.join(outdir, "fig5_workloads.png"))
    fig_worstcase(d, os.path.join(outdir, "fig6_worstcase.png"))
    fig_model(lat, models, os.path.join(outdir, "fig7_model_fit.png"))
    fig_learning_curve(d, os.path.join(outdir, "fig8_learning_curve.png"))
    fig_decisions(d, os.path.join(outdir, "fig9_decisions.png"))
    write_summary(d, lat, models, os.path.join(outdir, "summary.md"))
    print(f"wrote {outdir}/summary.md and 9 figures")


if __name__ == "__main__":
    main()
