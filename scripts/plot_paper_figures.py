#!/usr/bin/env python3
"""
plot_paper_figures.py - IEEE two-column figures for the Vespera paper.

Reads the benchmark CSVs of milestones M2-M5 and writes vector PDF + 300 DPI
PNG figures to paper/figures/:

  fig2_memory_simd            pattern-scan throughput (scalar/SSE2/AVX2) + PointerChain/Watcher latency
  fig3_net_bridge_impairment  direct ENet vs NetBridge game-thread cost | Reliable vs Unreliable under loss/delay
  fig4_scene_barrier          3-node barrier convergence per fault scenario (+ 0 deadlocks, recovery)
  fig5_adapter_e2e_unload     live 60 Hz frame cost baseline/C++/Lua + LoC | 50-cycle inject/unload times
  fig6_godot4_real_engine     Godot 4.3 position sync trajectory + latency | 20-cycle Clean Unload

Usage:  python scripts/plot_paper_figures.py [--root <repo>] [--out paper/figures]
Requires: matplotlib, pandas, numpy. Style follows mem-pointer-lab's
scripts/plot_benchmarks.py (Okabe-Ito palette, light dashed grid, no top/right spines).
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import pandas as pd  # noqa: E402

# Okabe-Ito, colour-blind safe (same palette as mem-pointer-lab).
C = {
    "blue": "#0072B2",
    "orange": "#E69F00",
    "green": "#009E73",
    "red": "#D55E00",
    "purple": "#CC79A7",
    "sky": "#56B4E9",
    "grey": "#7F7F7F",
    "yellow": "#F0E442",
}
BACKEND_COLORS = {"scalar": C["grey"], "sse2": C["sky"], "avx2": C["blue"]}
COL1 = 3.5   # IEEE single column width (in)
COL2 = 7.16  # IEEE double column width (in)


def setup_style() -> None:
    plt.rcParams.update(
        {
            "figure.dpi": 100,
            "savefig.dpi": 300,
            "font.family": "serif",
            "font.serif": ["Times New Roman", "Times", "DejaVu Serif"],
            "mathtext.fontset": "stix",
            "font.size": 8,
            "axes.titlesize": 8.5,
            "axes.titleweight": "bold",
            "axes.labelsize": 8,
            "xtick.labelsize": 7,
            "ytick.labelsize": 7,
            "axes.spines.top": False,
            "axes.spines.right": False,
            "axes.grid": True,
            "grid.alpha": 0.25,
            "grid.linestyle": "--",
            "legend.fontsize": 6.8,
            "legend.frameon": False,
            "pdf.fonttype": 42,
            "ps.fonttype": 42,
        }
    )


def save(fig: plt.Figure, out: Path, name: str) -> list[Path]:
    fig.tight_layout()
    written = []
    for ext in ("pdf", "png"):
        p = out / f"{name}.{ext}"
        fig.savefig(p, bbox_inches="tight")
        written.append(p)
    plt.close(fig)
    print(f"  wrote {name}.pdf / .png")
    return written


def read(root: Path, rel: str) -> pd.DataFrame:
    p = root / rel
    if not p.exists():
        alt = root / "results" / Path(rel).name
        if alt.exists():
            p = alt
        else:
            raise FileNotFoundError(f"missing benchmark CSV: {p}")
    return pd.read_csv(p)


def bar_labels(ax, bars, fmt="{:.1f}", dy=0.0, size=6.0, rotation=0):
    for b in bars:
        h = b.get_height()
        if np.isfinite(h) and h > 0:
            ax.annotate(fmt.format(h), (b.get_x() + b.get_width() / 2, h), xytext=(0, 1.5 + dy),
                        textcoords="offset points", ha="center", va="bottom", fontsize=size, rotation=rotation)


# --------------------------------------------------------------------------
# Fig. 2 - memory / probe micro-benchmarks (bench_m5/memory_hook_bench.csv)
# --------------------------------------------------------------------------
def fig2(root: Path, out: Path):
    df = read(root, "out/bench_m5/memory_hook_bench.csv")
    scan = df[df.category == "scan"].copy()
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(COL2, 2.55), gridspec_kw={"width_ratios": [1.25, 1]})

    groups = [(16, "short_8B"), (16, "long_24B"), (64, "short_8B"), (64, "long_24B")]
    labels = [f"{mib} MiB\n{'8 B' if p.startswith('short') else '24 B'} sig." for mib, p in groups]
    x = np.arange(len(groups))
    w = 0.26
    for i, be in enumerate(["scalar", "sse2", "avx2"]):
        vals, spd = [], []
        for mib, pat in groups:
            r = scan[(scan.buffer_mib == mib) & (scan["case"] == pat) & (scan.backend == be)]
            vals.append(float(r.throughput_gib_s.iloc[0]))
            spd.append(float(r.speedup_vs_scalar.iloc[0]))
        bars = ax1.bar(x + (i - 1) * w, vals, w, color=BACKEND_COLORS[be], label=be.upper() if be != "scalar" else "Scalar",
                       edgecolor="black", linewidth=0.4)
        if be != "scalar":
            for b, s in zip(bars, spd):
                ax1.annotate(f"{s:.1f}x", (b.get_x() + b.get_width() / 2, b.get_height()), xytext=(0, 1.5),
                             textcoords="offset points", ha="center", va="bottom", fontsize=5.8)
    ax1.set_xticks(x, labels)
    ax1.set_ylabel("Scan throughput (GiB/s)")
    ax1.set_title("(a) IDA masked signature scan")
    ax1.legend(ncol=3, loc="upper right")
    ax1.set_ylim(0, scan.throughput_gib_s.max() * 1.25)

    lat = df[df.category != "scan"].copy()
    names, p50, p95, p99, colors = [], [], [], [], []
    r = lat[lat.category == "chain"].iloc[0]
    names.append("Chain\nresolve")
    p50.append(r.p50_ns); p95.append(r.p95_ns); p99.append(r.p99_ns); colors.append(C["green"])
    for n in (1, 16, 64):
        for path, col in (("unchanged", C["sky"]), ("changed", C["orange"])):
            rr = lat[(lat.category == "watch") & (lat.watches == n) & (lat.path == path)].iloc[0]
            names.append(f"Poll {n}\n{'chg' if path == 'changed' else 'idle'}")
            p50.append(rr.p50_ns); p95.append(rr.p95_ns); p99.append(rr.p99_ns); colors.append(col)
    xx = np.arange(len(names))
    p50 = np.array(p50) / 1000.0; p95 = np.array(p95) / 1000.0; p99 = np.array(p99) / 1000.0
    ax2.bar(xx, p50, 0.62, color=colors, edgecolor="black", linewidth=0.4)
    ax2.errorbar(xx, p50, yerr=[np.zeros_like(p50), p95 - p50], fmt="none", ecolor="black", elinewidth=0.6, capsize=2)
    ax2.scatter(xx, p99, marker="_", s=40, color=C["red"], zorder=3, label="p99")
    ax2.set_yscale("log")
    ax2.set_xticks(xx, names, fontsize=6)
    ax2.set_ylabel(r"Latency per call ($\mu$s, log)")
    ax2.set_title("(b) 4-level PointerChain / MemoryWatcher")
    from matplotlib.patches import Patch
    ax2.legend(handles=[Patch(color=C["green"], label="resolve()"), Patch(color=C["sky"], label="poll(), unchanged"),
                        Patch(color=C["orange"], label="poll(), all changed"),
                        plt.Line2D([], [], color="black", lw=0.6, label="p50 bar, p95 whisker"),
                        plt.Line2D([], [], marker="_", ls="", color=C["red"], label="p99")],
               loc="upper left", fontsize=5.8)
    return save(fig, out, "fig2_memory_simd")


# --------------------------------------------------------------------------
# Fig. 3 - NetBridge isolation + weak network (bench_m2)
# --------------------------------------------------------------------------
def fig3(root: Path, out: Path):
    iso = read(root, "out/bench_m2/bridge_isolation.csv")
    imp = read(root, "out/bench_m2/transport_impairment.csv")
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(COL2, 2.6), gridspec_kw={"width_ratios": [1, 1.35]})

    ppf = sorted(iso.packets_per_frame.unique())
    x = np.arange(len(ppf))
    w = 0.38
    for i, (mode, col, lab) in enumerate([("direct_sync_enet", C["red"], "Direct ENet on game thread"),
                                          ("decoupled_netbridge", C["blue"], "NetBridge (SPSC + net thread)")]):
        sub = iso[iso["mode"] == mode].set_index("packets_per_frame").loc[ppf]
        pos = x + (i - 0.5) * w
        ax1.bar(pos, sub.p50_us, w, color=col, alpha=0.9, label=f"{lab} p50", edgecolor="black", linewidth=0.4)
        ax1.errorbar(pos, sub.p50_us, yerr=[np.zeros(len(ppf)), sub.p95_us - sub.p50_us], fmt="none", ecolor="black",
                     elinewidth=0.6, capsize=2)
        ax1.scatter(pos, sub.p99_us, marker="_", s=50, color="black", zorder=3)
        for p, (_, r) in zip(pos, sub.iterrows()):
            lost = 1.0 - r.echoes_received / r.packets_sent
            if lost > 0.001:
                ax1.annotate(f"{lost * 100:.1f}% lost", (p, r.p99_us), xytext=(0, 3), textcoords="offset points",
                             ha="center", fontsize=5.8, color=C["red"], fontweight="bold")
    for xi, k in zip(x, ppf):
        d = iso[(iso["mode"] == "direct_sync_enet") & (iso.packets_per_frame == k)].iloc[0]
        b = iso[(iso["mode"] == "decoupled_netbridge") & (iso.packets_per_frame == k)].iloc[0]
        ax1.annotate(f"p99 {d.p99_us / b.p99_us:.1f}x", (xi, max(d.p99_us, b.p99_us) * 1.18), ha="center", fontsize=6)
    ax1.set_xticks(x, [f"{k} pkt/frame" for k in ppf])
    ax1.set_ylabel(r"Game-thread net cost per frame ($\mu$s)")
    ax1.set_title("(a) Thread decoupling (p50 bar, p95 whisker, p99 tick)")
    ax1.set_ylim(0, iso.p99_us.max() * 1.45)
    ax1.legend(loc="upper center", bbox_to_anchor=(0.5, -0.16), ncol=1, fontsize=5.8)

    lb = imp[imp.backend == "loopback"].copy()
    lb = lb[(lb.base_oneway_ms > 0)]
    cfgs = lb.drop_duplicates("config")[["config", "loss_rate", "base_oneway_ms"]].sort_values(["base_oneway_ms", "loss_rate"])
    xx = np.arange(len(cfgs))
    w2 = 0.38
    for i, (flag, col) in enumerate([("reliable", C["orange"]), ("unreliable", C["green"])]):
        sub = lb[lb["flags"] == flag].set_index("config").loc[cfgs.config]
        pos = xx + (i - 0.5) * w2
        ax2.bar(pos, sub.rtt_p50_us / 1000.0, w2, color=col, label=f"{flag.capitalize()} RTT p50", edgecolor="black",
                linewidth=0.4)
        ax2.errorbar(pos, sub.rtt_p50_us / 1000.0, yerr=[np.zeros(len(pos)), (sub.rtt_p99_us - sub.rtt_p50_us) / 1000.0],
                     fmt="none", ecolor="black", elinewidth=0.6, capsize=2)
    ax2.set_xticks(xx, [f"{int(r.loss_rate * 100)}% loss\n{int(r.base_oneway_ms)} ms" for r in cfgs.itertuples()], fontsize=6)
    ax2.set_ylabel("RTT (ms), p50 bar / p99 whisker")
    ax2.set_title("(b) Reliable vs Unreliable under loss + delay")
    ax3 = ax2.twinx()
    ax3.spines["right"].set_visible(True)
    ax3.grid(False)
    for flag, col, mk in [("reliable", C["orange"], "o"), ("unreliable", C["green"], "s")]:
        sub = lb[lb["flags"] == flag].set_index("config").loc[cfgs.config]
        ax3.plot(xx, sub.delivery_rate * 100, marker=mk, ms=3, lw=0.9, ls="--", color=col, label=f"{flag.capitalize()} delivery")
    ax3.set_ylim(70, 102)
    ax3.set_ylabel("Echo delivery rate (%)")
    h1, l1 = ax2.get_legend_handles_labels()
    h2, l2 = ax3.get_legend_handles_labels()
    ax2.legend(h1 + h2, l1 + l2, loc="upper center", bbox_to_anchor=(0.5, -0.27), ncol=4, fontsize=5.6)
    return save(fig, out, "fig3_net_bridge_impairment")


# --------------------------------------------------------------------------
# Fig. 4 - scene barrier (bench_m3/scene_barrier_eval.csv)
# --------------------------------------------------------------------------
def fig4(root: Path, out: Path):
    df = read(root, "out/bench_m3/scene_barrier_eval.csv")
    nice = {
        "clean": "Clean",
        "loss5_delay20": "5% loss\n20 ms",
        "loss10_delay50": "10% loss\n50 ms",
        "asymmetric_load": "Asym. load\n50/500 ms",
        "peer_disconnect_mid_transition": "Peer drop\nmid-trans.",
        "timeout_abort_recovery": "Timeout\nabort",
    }
    fig, ax = plt.subplots(figsize=(COL1 * 1.15, 2.6))
    x = np.arange(len(df))
    for i, r in enumerate(df.itertuples()):
        aborted = r.aborted > 0
        col = C["red"] if aborted else C["blue"]
        p50, p95, p99, mx = r.conv_p50_us / 1000, r.conv_p95_us / 1000, r.conv_p99_us / 1000, r.conv_max_us / 1000
        ax.add_patch(plt.Rectangle((i - 0.28, p50), 0.56, max(p95 - p50, p50 * 0.015), facecolor=col, alpha=0.35,
                                   edgecolor=col, linewidth=0.8))
        ax.plot([i - 0.28, i + 0.28], [p50, p50], color=col, lw=1.6)
        ax.plot([i, i], [p95, p99], color=col, lw=0.8)
        ax.scatter([i], [mx], marker="v", s=12, color=col, zorder=3)
        label = (f"{r.committed}/{r.trials} commit" if not aborted
                 else f"{r.aborted}/{r.trials} abort\n{r.recovery_commits}/{r.trials} recover")
        ax.annotate(label, (i, mx * 1.12), ha="center", va="bottom", fontsize=5.6, color=col)
    ax.set_yscale("log")
    ax.set_ylim(df.conv_p50_us.min() / 1000 * 0.6, df.conv_max_us.max() / 1000 * 3.2)
    ax.set_xticks(x, [nice.get(s, s) for s in df.scenario], fontsize=6)
    ax.set_ylabel("Barrier convergence (ms, log)")
    total = int(df.trials.sum())
    dead = int(df.deadlocks.sum())
    ax.set_title(f"3-node epoch-fenced barrier: {dead} deadlocks / {total} trials")
    ax.legend(handles=[plt.Rectangle((0, 0), 1, 1, facecolor=C["blue"], alpha=0.35, edgecolor=C["blue"], label="p50-p95 (commit)"),
                       plt.Rectangle((0, 0), 1, 1, facecolor=C["red"], alpha=0.35, edgecolor=C["red"], label="p50-p95 (timeout abort)"),
                       plt.Line2D([], [], marker="v", ls="", color="black", ms=3, label="max")],
              loc="upper left", fontsize=5.8)
    return save(fig, out, "fig4_scene_barrier")


# --------------------------------------------------------------------------
# Fig. 5 - adapters + live E2E (bench_m3/script_overhead, bench_m4/*)
# --------------------------------------------------------------------------
def fig5(root: Path, out: Path):
    e2e = read(root, "out/bench_m4/e2e_frame_overhead.csv")
    stress = read(root, "out/bench_m4/clean_unload_stress.csv")
    micro = read(root, "out/bench_m3/script_overhead.csv")
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(COL2, 2.6), gridspec_kw={"width_ratios": [1.2, 1]})

    nice = {"uninjected_baseline": "Uninjected\nbaseline", "injected_cpp_adapter": "Vespera +\nC++ plugin",
            "injected_lua_adapter": "Vespera +\nLua script"}
    cols = [C["grey"], C["blue"], C["green"]]
    x = np.arange(len(e2e))
    w = 0.25
    for i, (q, alpha) in enumerate([("tick_p50_us", 1.0), ("tick_p95_us", 0.65), ("tick_p99_us", 0.35)]):
        bars = ax1.bar(x + (i - 1) * w, e2e[q], w, color=cols, alpha=alpha, edgecolor="black", linewidth=0.4)
        bar_labels(ax1, bars, "{:.0f}", size=5.5)
    for xi, r in zip(x, e2e.itertuples()):
        budget = r.tick_mean_us / 16666.7 * 100
        txt = f"LoC {r.adapter_loc}\n{budget:.2f}% of 16.7 ms" if r.adapter_loc else f"mean {r.tick_mean_us:.1f} $\\mu$s"
        ax1.annotate(txt, (xi, e2e.tick_p99_us.max() * 1.18), ha="center", fontsize=5.8)
    ax1.set_ylim(0, e2e.tick_p99_us.max() * 1.45)
    ax1.set_xticks(x, [nice.get(m, m) for m in e2e["mode"]])
    ax1.set_ylabel(r"dummy_game_tick() cost ($\mu$s)")
    ax1.set_title("(a) Live 60 Hz frame cost (p50 / p95 / p99 bars)")
    nat = micro[micro.adapter.str.contains("native")].iloc[0]
    lua = micro[micro.adapter.str.contains("lua")].iloc[0]
    ax1.text(0.02, 0.62, f"isolated adapter tick: C++ {nat.tick_p50_us:.1f} $\\mu$s, Lua {lua.tick_p50_us:.1f} $\\mu$s\n"
             f"hot reload p50: C++ {nat.reload_p50_ms:.2f} ms, Lua {lua.reload_p50_ms:.2f} ms",
             transform=ax1.transAxes, va="top", fontsize=5.6, color="#333333",
             bbox={"facecolor": "white", "edgecolor": "#BBBBBB", "linewidth": 0.4, "pad": 2})

    ok = stress[(stress.inject_ok == 1) & (stress.unload_ok == 1) & (stress.module_unloaded == 1) & (stress.target_alive == 1)]
    data = [ok.inject_ms.values, ok[ok.adapter == "cpp"].unload_ms.values, ok[ok.adapter == "lua"].unload_ms.values]
    bp = ax2.boxplot(data, widths=0.5, patch_artist=True, showfliers=False)
    for patch, col in zip(bp["boxes"], [C["orange"], C["blue"], C["green"]]):
        patch.set_facecolor(col); patch.set_alpha(0.45)
    rng = np.random.default_rng(7)
    for i, d in enumerate(data, start=1):
        ax2.scatter(i + rng.uniform(-0.12, 0.12, len(d)), d, s=5, color="black", alpha=0.55, zorder=3)
    ax2.set_yscale("log")
    ax2.set_xticks([1, 2, 3], ["Inject\n(LoadLibraryW)", "Clean Unload\nC++ cycles", "Clean Unload\nLua cycles"])
    ax2.set_ylabel("Time (ms, log)")
    n = len(stress)
    ax2.set_title(f"(b) {len(ok)}/{n} consecutive cycles, 0 crashes")
    return save(fig, out, "fig5_adapter_e2e_unload")


# --------------------------------------------------------------------------
# Fig. 6 - Godot 4.3 real engine (bench_m5/godot4_*.csv)
# --------------------------------------------------------------------------
def fig6(root: Path, out: Path):
    ev = read(root, "out/bench_m5/godot4_e2e_eval.csv")
    un = read(root, "out/bench_m5/godot4_clean_unload.csv")
    sync = ev[ev.record == "sync"].sort_values("step")
    frame = ev[ev.record == "frame"].set_index("role")
    fig, (ax1, ax2, ax3) = plt.subplots(1, 3, figsize=(COL2, 2.55), gridspec_kw={"width_ratios": [1.15, 0.95, 1.05]})

    ax1.step(sync.step, sync.target_x, where="mid", color=C["grey"], lw=1.2, label="Host --cmd target x")
    ax1.scatter(sync.step, sync.client_local_x, marker="o", s=26, facecolor="none", edgecolor=C["blue"], lw=0.9,
                label="Client local_transform.x", zorder=3)
    ax1.scatter(sync.step, sync.client_global_x, marker="x", s=16, color=C["red"], lw=0.9,
                label="Client global_transform.x", zorder=4)
    ax1.set_xlabel("Command step")
    ax1.set_ylabel("Player x (world units)")
    max_err = float(sync.abs_error.max())
    ax1.set_title(f"(a) Live 3D sync, max |err| = {max_err:g}")
    ax1.set_xticks(sync.step)
    ax1.legend(loc="upper left", fontsize=5.6)
    loc = int(sync.lua_loc.iloc[0])
    ax1.text(0.98, 0.04, f"godot4_coop.lua: {loc} LoC\n5-level Node3D chain (Paper 1)", transform=ax1.transAxes,
             ha="right", va="bottom", fontsize=5.6)

    w = 0.38
    ax2.bar(sync.step - w / 2, sync.host_to_client_ms, w, color=C["blue"], label="Host hook -> client write",
            edgecolor="black", linewidth=0.3)
    ax2.bar(sync.step + w / 2, sync.cmd_to_client_ms, w, color=C["orange"], label="Host --cmd -> client write",
            edgecolor="black", linewidth=0.3)
    ax2.set_xlabel("Command step")
    ax2.set_ylabel("Latency (ms)")
    ax2.set_xticks(sync.step)
    h = frame.loc["host"]
    c = frame.loc["client"]
    ax2.set_title("(b) Sync latency & frame cost")
    ax2.text(0.02, 0.74,
             f"Godot FPS {h.fps_uninjected:.0f} -> {h.fps_injected:.0f} (host)\n"
             f"callback mean: host {h.callback_mean_us:.0f} $\\mu$s ({h.frame_budget_pct:.2f}%),\n"
             f"client {c.callback_mean_us:.0f} $\\mu$s ({c.frame_budget_pct:.2f}%) of frame",
             transform=ax2.transAxes, va="top", fontsize=5.4,
             bbox={"facecolor": "white", "edgecolor": "#BBBBBB", "linewidth": 0.4, "pad": 2})
    ax2.set_ylim(0, max(sync.cmd_to_client_ms.max(), sync.host_to_client_ms.max()) * 1.75)
    ax2.legend(loc="upper right", fontsize=5.4)

    ok = (un.inject_ok == 1) & (un.unload_ok == 1) & (un.module_unloaded == 1) & (un.target_alive == 1) & (un.still_rendering == 1)
    ax3.bar(un.cycle, un.unload_ms, color=np.where(ok, C["green"], C["red"]), edgecolor="black", linewidth=0.3,
            label="Clean Unload (ms)")
    ax3.plot(un.cycle, un.inject_ms, marker=".", ms=3, lw=0.8, color=C["purple"], label="Inject (ms)")
    ax3.set_xlabel("Cycle")
    ax3.set_ylabel("Time (ms)")
    ax3.set_title(f"(c) {int(ok.sum())}/{len(un)} unloads, {100 * ok.mean():.0f}% alive")
    ax3.set_ylim(0, un.unload_ms.max() * 1.4)
    ax3.set_xticks([1, 5, 10, 15, 20] if len(un) >= 20 else un.cycle)
    ax3.legend(loc="upper right", fontsize=5.6)
    return save(fig, out, "fig6_godot4_real_engine")


# --------------------------------------------------------------------------
# Fig. 7 - VAD-region read cache ablation (before vs after)
# --------------------------------------------------------------------------
def fig7(root: Path, out: Path):
    base_m = read(root, "results/vad_baseline_memory_hook_bench.csv")
    opt_m = read(root, "out/bench_m5/memory_hook_bench.csv")
    base_g = read(root, "results/vad_baseline_godot4_e2e_eval.csv")
    opt_g = read(root, "out/bench_m5/godot4_e2e_eval.csv")

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(COL2, 2.55), gridspec_kw={"width_ratios": [1.25, 1]})

    # (a) Microbenchmark: 4-lvl chain + 1/16/64 watches (unchanged p50, us, log)
    items = [
        ("Chain\n4-lvl", lambda d: float(d[d.category == "chain"].iloc[0].p50_ns) / 1000.0),
        ("Watch 1\n(idle)", lambda d: float(d[(d.category == "watch") & (d.watches == 1) & (d.path == "unchanged")].iloc[0].p50_ns) / 1000.0),
        ("Watch 16\n(idle)", lambda d: float(d[(d.category == "watch") & (d.watches == 16) & (d.path == "unchanged")].iloc[0].p50_ns) / 1000.0),
        ("Watch 64\n(idle)", lambda d: float(d[(d.category == "watch") & (d.watches == 64) & (d.path == "unchanged")].iloc[0].p50_ns) / 1000.0),
    ]
    b_vals = [fn(base_m) for _, fn in items]
    o_vals = [fn(opt_m) for _, fn in items]
    x = np.arange(len(items))
    w = 0.36
    b1 = ax1.bar(x - w / 2, b_vals, w, color=C["red"], alpha=0.85, edgecolor="black", linewidth=0.4,
                 label="Per-read VirtualQuery (baseline)")
    b2 = ax1.bar(x + w / 2, o_vals, w, color=C["blue"], alpha=0.9, edgecolor="black", linewidth=0.4,
                 label="VAD-region cache + SEH re-arm")
    for xi, bv, ov in zip(x, b_vals, o_vals):
        ax1.annotate(f"{bv / ov:.1f}x", (xi + w / 2, ov), xytext=(0, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=6.0, color=C["blue"], fontweight="bold")
    ax1.set_yscale("log")
    ax1.set_xticks(x, [lbl for lbl, _ in items])
    ax1.set_ylabel(r"p50 latency ($\mu$s, log)")
    ax1.set_title("(a) Microbenchmark probe speedup (10x-15x)")
    ax1.set_ylim(min(o_vals) * 0.5, max(b_vals) * 2.8)
    ax1.legend(loc="upper left", fontsize=5.8)

    # (b) Real Godot 4.3-stable: Host vs Client callback p50/p95/mean
    bf = base_g[base_g.record == "frame"].set_index("role")
    of = opt_g[opt_g.record == "frame"].set_index("role")
    roles = [("Host\n(p50)", "host", "callback_p50_us"),
             ("Host\n(mean)", "host", "callback_mean_us"),
             ("Client\n(p50)", "client", "callback_p50_us"),
             ("Client\n(mean)", "client", "callback_mean_us")]
    gb = [float(bf.loc[r, col]) for _, r, col in roles]
    go = [float(of.loc[r, col]) for _, r, col in roles]
    x2 = np.arange(len(roles))
    ax2.bar(x2 - w / 2, gb, w, color=C["red"], alpha=0.85, edgecolor="black", linewidth=0.4, label="Baseline")
    ax2.bar(x2 + w / 2, go, w, color=C["blue"], alpha=0.9, edgecolor="black", linewidth=0.4, label="VAD cache")
    for xi, bv, ov in zip(x2, gb, go):
        spd = bv / ov
        ax2.annotate(f"{ov:.1f}" if spd < 1.5 else f"{ov:.1f}\n({spd:.1f}x)", (xi + w / 2, ov), xytext=(0, 2),
                     textcoords="offset points", ha="center", va="bottom", fontsize=5.6, color=C["blue"],
                     fontweight="bold" if spd >= 2.0 else "normal")
        ax2.annotate(f"{bv:.1f}", (xi - w / 2, bv), xytext=(0, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=5.5, color="#444444")
    ax2.set_xticks(x2, [lbl for lbl, _, _ in roles])
    ax2.set_ylabel(r"Godot 4.3 callback cost ($\mu$s)")
    ax2.set_title("(b) Live Godot 4.3-stable (300 FPS) overhead")
    ax2.set_ylim(0, max(gb) * 1.32)
    hb_pct = float(bf.loc["host", "frame_budget_pct"])
    ho_pct = float(of.loc["host", "frame_budget_pct"])
    ax2.text(0.98, 0.96, f"Host frame budget:\n{hb_pct:.2f}% -> {ho_pct:.2f}%", transform=ax2.transAxes,
             ha="right", va="top", fontsize=6.0,
             bbox={"facecolor": "white", "edgecolor": "#BBBBBB", "linewidth": 0.4, "pad": 2.5})
    ax2.legend(loc="upper center", bbox_to_anchor=(0.42, 0.99), ncol=1, fontsize=5.6)
    return save(fig, out, "fig7_vad_cache_ablation")


# --------------------------------------------------------------------------
# Fig. 8 - Commercial UE5 DX12 (Jusant, 8.1 GiB, 22,298 VADs)
# --------------------------------------------------------------------------
def fig8(root: Path, out: Path):
    ev = read(root, "out/bench_m6/ue5_jusant_eval.csv")
    un = read(root, "out/bench_m6/ue5_jusant_clean_unload.csv")
    fig, (ax1, ax2, ax3) = plt.subplots(1, 3, figsize=(COL2, 2.55), gridspec_kw={"width_ratios": [1.05, 1.10, 1.05]})

    # (a) Real 104 MiB UE5 .text SIMD scan throughput
    sc = ev[ev.record == "scan"].set_index("backend")
    bes = ["scalar", "sse2", "avx2"]
    vals = [float(sc.loc[b, "throughput_gib_s"]) for b in bes]
    spds = [float(sc.loc[b, "speedup_vs_scalar"]) for b in bes]
    x1 = np.arange(len(bes))
    bars1 = ax1.bar(x1, vals, 0.56, color=[BACKEND_COLORS[b] for b in bes], edgecolor="black", linewidth=0.4)
    for b, v, s in zip(bars1, vals, spds):
        lbl = f"{v:.2f}" if s == 1.0 else f"{v:.2f}\n({s:.2f}x)"
        ax1.annotate(lbl, (b.get_x() + b.get_width() / 2, v), xytext=(0, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=5.7, fontweight="bold" if s > 1.0 else "normal")
    ax1.set_xticks(x1, ["Scalar", "SSE2", "AVX2"])
    ax1.set_ylabel("Throughput (GiB/s)")
    ax1.set_title("(a) Live UE5 104 MiB .text scan")
    ax1.set_ylim(0, max(vals) * 1.38)
    ax1.text(0.03, 0.96, "35,620 hits\n(100% agree)", transform=ax1.transAxes, va="top", fontsize=5.5,
             bbox={"facecolor": "white", "edgecolor": "#BBBBBB", "linewidth": 0.4, "pad": 2})

    # (b) 22,298-VAD 8.1 GiB read-cache ablation (log scale, us)
    rc = ev[ev.record == "read_cache"].set_index("case")
    qs = [("p50", "p50_ns"), ("p95", "p95_ns"), ("p99", "p99_ns"), ("mean", "mean_ns")]
    u_us = [float(rc.loc["uncached_virtualquery", c]) / 1000.0 for _, c in qs]
    c_us = [float(rc.loc["cached_16slot", c]) / 1000.0 for _, c in qs]
    x2 = np.arange(len(qs))
    w = 0.36
    ax2.bar(x2 - w / 2, u_us, w, color=C["red"], alpha=0.85, edgecolor="black", linewidth=0.4, label="Per-read VQ")
    ax2.bar(x2 + w / 2, c_us, w, color=C["blue"], alpha=0.90, edgecolor="black", linewidth=0.4, label="VAD cache")
    for xi, uv, cv in zip(x2, u_us, c_us):
        spd = uv / cv
        txt = f"{spd:,.0f}x" if spd >= 100 else f"{spd:.1f}x"
        ax2.annotate(txt, (xi + w / 2, cv), xytext=(1.5, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=5.1, color=C["blue"], fontweight="bold")
    ax2.set_yscale("log")
    ax2.set_xticks(x2, [q for q, _ in qs])
    ax2.set_ylabel(r"Read latency ($\mu$s, log)")
    ax2.set_title("(b) 8.1 GiB / 22.3k-VAD read cache")
    ax2.set_ylim(min(c_us) * 0.4, max(u_us) * 4.0)
    ax2.legend(loc="upper left", fontsize=5.5)

    # (c) 15-cycle live UE5 DX12 Clean Unload stress (alternating C++ / Lua)
    ok = (un.inject_ok == 1) & (un.first_frame_ok == 1) & (un.unload_ok == 1) & (un.module_unloaded == 1) & (un.target_alive == 1)
    bar_cols = [C["blue"] if a == "dll" else C["green"] for a in un.adapter]
    ax3.bar(un.cycle, un.unload_ms, color=bar_cols, alpha=0.85, edgecolor="black", linewidth=0.3)
    ax3.plot(un.cycle, un.inject_ms, marker=".", ms=3, lw=0.8, color=C["purple"], label="Inject (ms)")
    ax3.set_xlabel("Cycle")
    ax3.set_ylabel("Time (ms)")
    ax3.set_title(f"(c) {int(ok.sum())}/{len(un)} DX12 unloads, 0 crashes")
    ax3.set_ylim(0, un.unload_ms.max() * 1.48)
    ax3.set_xticks([1, 5, 10, 15])
    from matplotlib.patches import Patch
    ax3.legend(handles=[Patch(facecolor=C["blue"], edgecolor="black", lw=0.3, label="Unload (C++ 8.6 us)"),
                        Patch(facecolor=C["green"], edgecolor="black", lw=0.3, label="Unload (Lua 26.8 us)"),
                        plt.Line2D([], [], marker=".", lw=0.8, color=C["purple"], label="Inject (4.3-8.4 ms)")],
               loc="upper right", fontsize=5.2)
    return save(fig, out, "fig8_ue5_dx12")


# --------------------------------------------------------------------------
# Fig. 9 - Commercial RE Engine DX12 (Devil May Cry 5, 10.4 GiB, REFramework)
# --------------------------------------------------------------------------
def fig9(root: Path, out: Path):
    ev1 = read(root, "results/reengine_dmc5_eval.csv")
    ev_on = read(root, "results/reengine_dmc5_scene60_eval.csv")
    ev_off = read(root, "results/reengine_dmc5_scene60_off_eval.csv")
    fig, (ax1, ax2, ax3) = plt.subplots(1, 3, figsize=(COL2, 2.55), gridspec_kw={"width_ratios": [1.02, 1.12, 1.06]})

    # (a) Live RE Engine 69.3 MiB .text SIMD scan (run 1: 13.6x SSE2; 60s combat: 10.1x AVX2 8.81 GiB/s)
    sc = ev1[ev1.record == "scan"].set_index("backend")
    bes = ["scalar", "sse2", "avx2"]
    vals = [float(sc.loc[b, "throughput_gib_s"]) for b in bes]
    spds = [float(sc.loc[b, "speedup_vs_scalar"]) for b in bes]
    x1 = np.arange(len(bes))
    bars1 = ax1.bar(x1, vals, 0.56, color=[BACKEND_COLORS[b] for b in bes], edgecolor="black", linewidth=0.4)
    for b, v, s in zip(bars1, vals, spds):
        lbl = f"{v:.2f}" if s == 1.0 else f"{v:.2f}\n({s:.1f}x)"
        ax1.annotate(lbl, (b.get_x() + b.get_width() / 2, v), xytext=(0, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=5.7, fontweight="bold" if s > 1.0 else "normal")
    ax1.set_xticks(x1, ["Scalar", "SSE2", "AVX2"])
    ax1.set_ylabel("Throughput (GiB/s)")
    ax1.set_title("(a) RE Engine 69.3 MiB .text scan")
    ax1.set_ylim(0, max(vals) * 1.40)
    ax1.text(0.03, 0.96, "23,571 hits (100% agree)\nCombat peak: 8.81 GiB/s", transform=ax1.transAxes, va="top",
             fontsize=5.3, bbox={"facecolor": "white", "edgecolor": "#BBBBBB", "linewidth": 0.4, "pad": 2})

    # (b) 10.4 GiB / 17.4k-VAD read-cache ablation (log scale, us)
    rc = ev1[ev1.record == "read_cache"].set_index("case")
    qs = [("p50", "p50_ns"), ("p95", "p95_ns"), ("p99", "p99_ns"), ("mean", "mean_ns")]
    u_us = [float(rc.loc["uncached_virtualquery", c]) / 1000.0 for _, c in qs]
    c_us = [float(rc.loc["cached_16slot", c]) / 1000.0 for _, c in qs]
    x2 = np.arange(len(qs))
    w = 0.36
    ax2.bar(x2 - w / 2, u_us, w, color=C["red"], alpha=0.85, edgecolor="black", linewidth=0.4, label="Per-read VQ")
    ax2.bar(x2 + w / 2, c_us, w, color=C["blue"], alpha=0.90, edgecolor="black", linewidth=0.4, label="VAD cache")
    for xi, uv, cv in zip(x2, u_us, c_us):
        spd = uv / cv
        txt = f"{spd:,.0f}x" if spd >= 100 else f"{spd:.1f}x"
        ax2.annotate(txt, (xi + w / 2, cv), xytext=(1.5, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=5.1, color=C["blue"], fontweight="bold")
    ax2.set_yscale("log")
    ax2.set_xticks(x2, [q for q, _ in qs])
    ax2.set_ylabel(r"Read latency ($\mu$s, log)")
    ax2.set_title("(b) 10.4 GiB / 17.4k-VAD read cache")
    ax2.set_ylim(min(c_us) * 0.4, max(u_us) * 4.5)
    ax2.legend(loc="upper left", fontsize=5.4)

    # (c) Frame-probe 16-read cost: penetration (1,662 fails) vs 60s combat steady-state (mitigations on vs off)
    p_pen = ev1[(ev1.record == "frame") & (ev1.case == "probe_16_reads")].iloc[0]
    p_off = ev_off[(ev_off.record == "frame") & (ev_off.case == "probe_16_reads")].iloc[0]
    p_on = ev_on[(ev_on.record == "frame") & (ev_on.case == "probe_16_reads")].iloc[0]
    labels = ["Run 1\n(1,662 fails)", "60s Combat\n(Off, 0 fails)", "60s Combat\n(On, 0 fails)"]
    p50s = [float(p_pen["p50_ns"]) / 1000.0, float(p_off["p50_ns"]) / 1000.0, float(p_on["p50_ns"]) / 1000.0]
    p99s = [float(p_pen["p99_ns"]) / 1000.0, float(p_off["p99_ns"]) / 1000.0, float(p_on["p99_ns"]) / 1000.0]
    x3 = np.arange(len(labels))
    w3 = 0.34
    ax3.bar(x3 - w3 / 2, p50s, w3, color=C["blue"], alpha=0.90, edgecolor="black", linewidth=0.4, label="p50")
    ax3.bar(x3 + w3 / 2, p99s, w3, color=C["sky"], alpha=0.85, edgecolor="black", linewidth=0.4, label="p99")
    for xi, v50, v99 in zip(x3, p50s, p99s):
        ax3.annotate(f"{v50:.1f}", (xi - w3 / 2, v50), xytext=(0, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=5.4, fontweight="bold")
        ax3.annotate(f"{v99:.1f}", (xi + w3 / 2, v99), xytext=(0, 2), textcoords="offset points",
                     ha="center", va="bottom", fontsize=5.2, color="#444444")
    ax3.set_xticks(x3, labels, fontsize=6.0)
    ax3.set_ylabel(r"16-read probe cost ($\mu$s)")
    ax3.set_title("(c) Cache penetration & 60s steady-state")
    ax3.set_ylim(0, max(p99s) * 1.42)
    ax3.legend(loc="upper right", ncol=2, fontsize=5.4)
    ax3.text(0.98, 0.80, "53/53 unloads (0 crashes)\nNeg-cache FI: 799->1 VQ", transform=ax3.transAxes,
             ha="right", va="top", fontsize=5.2,
             bbox={"facecolor": "white", "edgecolor": "#BBBBBB", "linewidth": 0.4, "pad": 2})
    return save(fig, out, "fig9_reengine_dmc5")


# --------------------------------------------------------------------------
# Fig. 10 - what drives VirtualQuery cost (results/virtualquery_cost_sweep.csv)
# --------------------------------------------------------------------------
def fig10(root: Path, out: Path):
    from matplotlib.patches import Patch

    df = read(root, "results/virtualquery_cost_sweep.csv")
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(COL2, 2.55))

    vad = df[df.factor == "vad_count"]
    series = [
        ("vq_per_read", 0, 16, C["grey"], "o", "-", "VirtualQuery per read"),
        ("vq_per_read", 4, 16, C["red"], "o", "--", "VirtualQuery per read, 4 churn threads"),
        ("vespera_cache", 0, 16, C["blue"], "s", "-", "Region cache, W=16"),
        ("vespera_cache", 4, 16, C["sky"], "s", "--", "Region cache, W=16, churn"),
        ("vespera_cache", 0, 64, C["orange"], "^", "-", "Region cache, W=64 (> 16 slots)"),
    ]
    for path, churn, w, col, mk, ls, lab in series:
        sub = vad[(vad.path == path) & (vad.churn_threads == churn) & (vad.working_set == w)].sort_values("measured_vads")
        ax1.plot(sub.measured_vads, sub.p50_ns, marker=mk, ms=3, lw=1.0, ls=ls, color=col, label=lab)
    ax1.set_xscale("log")
    ax1.set_yscale("log")
    ax1.set_xlabel("VADs in process (measured)")
    ax1.set_ylabel("Per-read latency p50 (ns)")
    ax1.set_title("(a) VAD count: flat")
    ax1.legend(loc="center", fontsize=5.6, ncol=2)

    run = df[df.factor == "run_length"]
    for path, col, mk, lab in (("vq_per_read", C["red"], "o", "VirtualQuery per read"),
                               ("page_query_per_read", C["green"], "^", "Page query per read (sentinel)"),
                               ("vespera_cache", C["blue"], "s", "Region cache (W=16)")):
        sub = run[run.path == path].sort_values("region_kib")
        if sub.empty:
            continue
        mib = sub.region_kib / 1024.0
        ax2.plot(mib, sub.p50_ns, marker=mk, ms=3, lw=1.0, color=col, label=f"{lab} p50")
        ax2.fill_between(mib, sub.p50_ns, sub.p99_ns, color=col, alpha=0.15, lw=0)
    ax2.set_xscale("log")
    ax2.set_yscale("log")
    ax2.set_xlabel("Resident run after queried address (MiB)")
    ax2.set_ylabel("Per-read latency (ns)")
    ax2.set_title("(b) Resident run length: dominant")
    ax2.legend(loc="upper left", fontsize=5.8, handles=ax2.get_legend_handles_labels()[0] +
               [Patch(color=C["grey"], alpha=0.25, label="p50-p99 band")])
    return save(fig, out, "fig10_virtualquery_cost")


# --------------------------------------------------------------------------
# Fig. 11 - concurrent PAGE_GUARD tripwire race (results/guard_race_stress.csv)
# --------------------------------------------------------------------------
def fig11(root: Path, out: Path):
    df = read(root, "results/guard_race_stress.csv")
    df = df[(df.reader != "no_reader") & (df.readers == 4)].copy()
    df["miss_pct"] = df.tripwire_missed / df.cycles * 100
    df["spur_pct"] = df.spurious_faults / df.cycles * 100
    df["ok_pct"] = df.reader_ok_ratio * 100
    variants = [("seh_only", "SEH only (no re-arm)", C["grey"], "X"),
                ("vq_per_read_rearm", "VirtualQuery per read + re-arm", C["purple"], "D"),
                ("vespera_cache_ttl0", "Region cache, TTL 0", C["red"], "o"),
                ("vespera_cache_ttl1", "Region cache, TTL 1 ms", C["orange"], "o"),
                ("vespera_cache_ttl10", "Region cache, TTL 10 ms", C["green"], "o"),
                ("vespera_cache_ttl100", "Region cache, TTL 100 ms", C["blue"], "s"),
                ("vespera_sentinel", "Guard sentinels + TTL 100 ms (default)", "#111111", "*")]
    fig, axes = plt.subplots(1, 2, figsize=(COL2, 2.7), sharey=True)
    for ax, (pc, title) in zip(axes, (("hammer", "(a) Unpaced readers"), ("frame300", "(b) 300 FPS frame bursts"))):
        for rd, lab, col, mk in variants:
            sub = df[(df.reader == rd) & (df.pacing == pc)]
            if sub.empty:
                continue
            x, y = sub.ok_pct.mean(), sub.miss_pct.mean()
            ax.errorbar(x, y, xerr=[[x - sub.ok_pct.min()], [sub.ok_pct.max() - x]],
                        yerr=[[y - sub.miss_pct.min()], [sub.miss_pct.max() - y]], fmt=mk, ms=4.5, color=col,
                        ecolor=col, elinewidth=0.6, capsize=1.5, label=lab)
            ax.scatter(x, max(sub.spur_pct.mean(), 1e-3), marker="_", s=60, color=col, zorder=3)
        ax.set_yscale("log")
        ax.set_ylim(1e-3, 200)
        ax.set_xlim(-3, 103)
        ax.set_xlabel("Reader availability: reads returning data (%)")
        ax.set_title(title)
    axes[0].set_ylabel("Host tripwire cycles missed (%)")
    axes[1].legend(loc="upper left", fontsize=5.4)
    axes[0].text(0.02, 0.97, "4 readers; markers = missed tripwires,\n'_' = spurious faults; whiskers = min-max of 5 runs",
                 transform=axes[0].transAxes, va="top", fontsize=5.4, color="#333333")
    return save(fig, out, "fig11_guard_race")


def fig12(root: Path, out: Path):
    from fit_guard_model import guard_model
    sweep = read(root, "results/guard_period_sweep.csv")
    model = guard_model(root)
    model = model[model.experiment == "period_sweep"]
    variants = [("vq_per_read_rearm", "VirtualQuery per read", C["purple"], "D", None),
                ("vespera_cache_ttl0", "Cache, TTL 0", C["red"], "o", None),
                ("vespera_cache_ttl1", "Cache, TTL 1 ms", C["orange"], "o", 1.0),
                ("vespera_cache_ttl10", "Cache, TTL 10 ms", C["green"], "o", 10.0),
                ("vespera_cache_ttl100", "Cache, TTL 100 ms", C["blue"], "s", 100.0),
                ("vespera_sentinel", "Guard sentinels (default)", "#111111", "*", None)]
    agg = sweep.groupby(["reader", "period_ms"]).agg(ok=("reader_ok", "sum"), reads=("reader_reads", "sum"),
                                                     miss=("tripwire_missed", "sum"), cyc=("cycles", "sum")).reset_index()
    agg["avail"] = agg.ok / agg.reads * 100
    agg["miss_pct"] = agg.miss / agg.cyc * 100
    fig, axes = plt.subplots(1, 2, figsize=(COL2, 2.5))
    for rd, lab, col, mk, ttl in variants:
        a = agg[agg.reader == rd].sort_values("period_ms")
        if a.empty:
            continue
        axes[0].plot(a.period_ms, a.avail, mk, ms=4, color=col, label=lab)
        axes[1].plot(a.period_ms, a.miss_pct.clip(lower=1e-3), mk, ms=4, color=col)
        if ttl is not None:
            mm = model[model.ttl_ms == ttl].sort_values("period_ms")
            axes[0].plot(mm.period_ms, mm.pred_avail * 100, "-", lw=0.9, color=col, alpha=0.8)
            axes[1].plot(mm.period_ms, (mm.pred_miss * 100).clip(lower=1e-3), "-", lw=0.9, color=col, alpha=0.8)
    for ax in axes:
        ax.set_xscale("log")
        ax.set_xlabel("Host guard toggle period P (ms)")
    axes[0].set_ylim(-3, 103)
    axes[0].set_ylabel("Reader availability (%)")
    axes[0].set_title("(a) Availability recovers once P exceeds q T")
    axes[1].set_yscale("log")
    axes[1].set_ylabel("Host tripwire cycles missed (%)")
    axes[1].set_title("(b) Misses per cycle: model vs. measured")
    axes[0].legend(loc="lower right", fontsize=5.4)
    axes[1].set_ylim(5e-4, 60)
    axes[1].text(0.02, 0.97, "markers = measured (4 readers, 300 FPS, 3 runs; lines = TTL model)",
                 transform=axes[1].transAxes, va="top", fontsize=5.4, color="#333333")
    return save(fig, out, "fig12_guard_period")


def main() -> int:
    here = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", type=Path, default=here, help="repository root (contains out/bench_m* and results/)")
    ap.add_argument("--out", type=Path, default=None, help="output directory (default <root>/paper/figures)")
    ap.add_argument("--only", type=str, default=None, help="generate only one figure, e.g. fig9")
    args = ap.parse_args()
    out = args.out or (args.root / "paper" / "figures")
    out.mkdir(parents=True, exist_ok=True)
    setup_style()
    print(f"plot_paper_figures: reading {args.root} -> {out}")
    figs = {"fig2": fig2, "fig3": fig3, "fig4": fig4, "fig5": fig5, "fig6": fig6, "fig7": fig7, "fig8": fig8, "fig9": fig9,
            "fig10": fig10, "fig11": fig11, "fig12": fig12}
    targets = [figs[args.only]] if args.only else list(figs.values())
    written = []
    try:
        for f in targets:
            written += f(args.root, out)
    except (FileNotFoundError, KeyError, IndexError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    print(f"done: {len(written)} files")
    return 0


if __name__ == "__main__":
    sys.exit(main())
