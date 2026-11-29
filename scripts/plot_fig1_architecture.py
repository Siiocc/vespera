#!/usr/bin/env python3
"""
plot_fig1_architecture.py - IEEE double-column system architecture diagram for Vespera.
Outputs paper/figures/fig1_architecture.pdf (vector) and .png (300 DPI).
"""
from __future__ import annotations

from pathlib import Path
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.patches import FancyBboxPatch, FancyArrowPatch  # noqa: E402

C = {
    "blue": "#0072B2",
    "orange": "#E69F00",
    "green": "#009E73",
    "red": "#D55E00",
    "purple": "#CC79A7",
    "grey": "#555555",
    "light_blue": "#EAF3FA",
    "light_green": "#E7F6F1",
    "light_orange": "#FDF5E6",
    "light_purple": "#F9EFF5",
    "light_grey": "#F4F5F7",
    "light_red": "#FCEEE7",
}


def setup_style() -> None:
    plt.rcParams.update(
        {
            "font.family": "serif",
            "font.serif": ["Times New Roman", "Times", "DejaVu Serif"],
            "mathtext.fontset": "stix",
            "pdf.fonttype": 42,
            "ps.fonttype": 42,
            "savefig.dpi": 300,
        }
    )


def box(ax, x, y, w, h, title, subtitle="", fc="white", ec="#333333", lw=1.0,
        title_size=8.4, sub_size=6.6, title_color="#111111", ls="-", pad=0.05, title_y=None, sub_y=None):
    p = FancyBboxPatch(
        (x, y), w, h,
        boxstyle=f"round,pad={pad},rounding_size=0.10",
        facecolor=fc, edgecolor=ec, linewidth=lw, linestyle=ls, zorder=2
    )
    ax.add_patch(p)
    if subtitle:
        ty = y + h * 0.72 if title_y is None else title_y
        sy = y + h * 0.32 if sub_y is None else sub_y
        ax.text(x + w / 2, ty, title, ha="center", va="center",
                fontsize=title_size, fontweight="bold", color=title_color, zorder=3)
        ax.text(x + w / 2, sy, subtitle, ha="center", va="center",
                fontsize=sub_size, color="#222222", linespacing=1.22, zorder=3)
    else:
        ty = y + h / 2 if title_y is None else title_y
        ax.text(x + w / 2, ty, title, ha="center", va="center",
                fontsize=title_size, fontweight="bold", color=title_color, zorder=3)


def arrow(ax, x1, y1, x2, y2, label="", color="#333333", lw=1.1, rad=0.0,
          lx=None, ly=None, lsize=6.5, ls="-", ha="center"):
    arr = FancyArrowPatch(
        (x1, y1), (x2, y2),
        arrowstyle="-|>,head_length=5.0,head_width=2.8",
        connectionstyle=f"arc3,rad={rad}",
        color=color, linewidth=lw, linestyle=ls, zorder=4
    )
    ax.add_patch(arr)
    if label:
        mx = (x1 + x2) / 2 if lx is None else lx
        my = (y1 + y2) / 2 if ly is None else ly
        ax.text(mx, my, label, ha=ha, va="center", fontsize=lsize, color=color,
                bbox={"facecolor": "white", "edgecolor": "none", "pad": 1.0, "alpha": 0.94}, zorder=5)


def main() -> None:
    setup_style()
    root = Path(__file__).resolve().parent.parent
    out = root / "paper" / "figures"
    out.mkdir(parents=True, exist_ok=True)

    fig, ax = plt.subplots(figsize=(11.0, 5.25))
    ax.set_xlim(0, 16.6)
    ax.set_ylim(0, 7.8)
    ax.axis("off")

    # 1. Host Process (Left: x = 0.15 .. 3.95)
    ax.add_patch(FancyBboxPatch((0.15, 1.40), 3.80, 6.20, boxstyle="round,pad=0.05,rounding_size=0.14",
                                facecolor=C["light_grey"], edgecolor=C["grey"], lw=1.0, ls="--", zorder=1))
    ax.text(2.05, 7.36, "Unmodified Target Process (x64)", ha="center", va="center",
            fontsize=8.8, fontweight="bold", color="#222222", zorder=3)

    # 2. Vespera Core Runtime (Center: x = 4.85 .. 11.65)
    ax.add_patch(FancyBboxPatch((4.85, 1.40), 6.80, 6.20, boxstyle="round,pad=0.05,rounding_size=0.14",
                                facecolor=C["light_blue"], edgecolor=C["blue"], lw=1.15, zorder=1))
    ax.text(8.25, 7.36, "Vespera Core Runtime (RuntimeContext — Zero Singletons)", ha="center", va="center",
            fontsize=8.8, fontweight="bold", color=C["blue"], zorder=3)

    # 3. Decoupled Network Subsystem (Right: x = 12.60 .. 16.45)
    ax.add_patch(FancyBboxPatch((12.60, 1.40), 3.85, 6.20, boxstyle="round,pad=0.05,rounding_size=0.14",
                                facecolor=C["light_green"], edgecolor=C["green"], lw=1.15, zorder=1))
    ax.text(14.525, 7.36, "Decoupled Network Subsystem", ha="center", va="center",
            fontsize=8.8, fontweight="bold", color=C["green"], zorder=3)

    # --- Left column boxes ---
    box(ax, 0.35, 5.75, 3.40, 1.22,
        "DllMain + Bootstrap Thread",
        "Loader-Lock safe CreateThread;\n7-step Dekker seq_cst Clean Unload",
        fc=C["light_red"], ec=C["red"], title_y=6.66, sub_y=6.12)

    box(ax, 0.35, 3.74, 3.40, 1.50,
        "Game / Render Thread",
        "DX11 Present · OpenGL SwapBuffers\nGenericTick / Unity PlayerLoop\n(guarded by InFlightGuard)",
        fc="white", ec="#444444", title_y=4.92, sub_y=4.22)

    box(ax, 0.35, 1.62, 3.40, 1.58,
        "Live Heap & Static Roots",
        "Multi-level C++ objects (e.g., Node3D)\nASLR roots · PAGE_GUARD traps\n(chains from Paper 1: mem-pointer-lab)",
        fc=C["light_orange"], ec=C["orange"], title_y=2.88, sub_y=2.16)

    # --- Center column boxes (width = 6.30, x = 5.08 .. 11.38) ---
    box(ax, 5.08, 5.52, 2.98, 1.45,
        "vespera::hook",
        "SafetyHook Inline + VTable RAII\nDX11 / OpenGL / GenericTick\nQuiescent unload barrier",
        fc="white", ec=C["blue"], title_y=6.66, sub_y=6.00)

    box(ax, 8.38, 5.52, 3.00, 1.45,
        "vespera::script",
        "Shadow-Copy C++ DLL (ABI check)\nSandboxed Lua 5.4 / Sol2 host\nHot-reload: 0.08–1.58 ms",
        fc=C["light_purple"], ec=C["purple"], title_y=6.66, sub_y=6.00)

    box(ax, 5.08, 3.54, 5.78, 1.48,
        "vespera::memory  (Safe Non-Invasive Probe Layer)",
        "16-slot VAD Region Cache + SEH PAGE_GUARD Re-Arm (7.2–14.8x)\n"
        "AVX2/SSE2 IDA Scanner (up to 9.1–13.2 GiB/s) · Zero-Alloc Chains & Watchers",
        fc="white", ec=C["blue"], sub_size=6.35, title_y=4.68, sub_y=4.02)

    box(ax, 5.08, 1.62, 6.30, 1.46,
        "vespera::net::StateSyncBus  (Dual-Channel Wire Protocol)",
        "Ch.1 Unreliable: high-frequency 3D state deltas (position / transform)\n"
        "Ch.0 Reliable: Epoch-Fenced SceneTransitionBarrier (quorum & timeout abort)",
        fc=C["light_orange"], ec=C["orange"], sub_size=6.35, title_y=2.76, sub_y=2.10)

    # --- Right column boxes ---
    box(ax, 12.82, 5.52, 3.40, 1.45,
        "Lock-Free SPSC Rings",
        "Cache-line padded (64 B)\ngame_to_net_ / net_to_game_\n(eliminates 60 Hz ENet throttling)",
        fc="white", ec=C["green"], title_y=6.66, sub_y=6.00)

    box(ax, 12.82, 3.54, 3.40, 1.48,
        "NetBridge (Dual Mode)",
        "Async: std::jthread + wake event\nSync: pump_on_game_thread\n(SteamAPI host compatibility)",
        fc="white", ec=C["green"], title_y=4.68, sub_y=4.02)

    box(ax, 12.82, 1.62, 3.40, 1.46,
        "ITransport Backends",
        "ENet UDP (direct / LAN)\nSteamworks P2P (AppID 480)\nLoopback + LinkProfile fault sim.",
        fc="white", ec=C["green"], title_y=2.76, sub_y=2.10)

    # --- Bottom Validation Banner ---
    box(ax, 0.15, 0.16, 16.30, 0.96,
        "Cross-Engine Validation Targets & Paper 1 -> Paper 2 Research Continuity",
        "Native Win32 C++ (dummy_game: 120 LoC C++ / 68 LoC Lua, 50/50 unloads)   |   "
        "Unmodified Godot 4.3 OpenGL 3.3 (Paper 1 5-lvl chain + 68 LoC Lua, 0.26% frame, 20/20 unloads)\n"
        "Commercial Unity 6 IL2CPP (Silver Pines Coop v1.0.0: Vespera-layered C# refactor, 48/48 offline tests, 131/131 compat, live verified)",
        fc="#F8FAFC", ec="#475569", lw=0.9, title_size=8.3, sub_size=6.6, title_y=0.90, sub_y=0.45)

    # --- Left gutter arrows (x = 3.80 .. 5.02) ---
    arrow(ax, 3.81, 6.36, 5.02, 6.36, "init /\nunload", color=C["red"], lsize=6.3, lx=4.41, ly=6.36)
    arrow(ax, 3.81, 4.70, 5.02, 5.88, "detour", color=C["blue"], lsize=6.3, lx=4.40, ly=5.40)
    arrow(ax, 3.81, 2.52, 5.02, 4.02, "cached\nSEH read", color=C["orange"], lsize=6.3, lx=4.41, ly=3.26)

    # --- Inside Center (dedicated right channel x = 11.18 avoids crossing vespera::memory text!) ---
    arrow(ax, 8.11, 6.24, 8.33, 6.24, "", color=C["blue"])
    arrow(ax, 9.55, 5.08, 9.55, 5.46, "watch delta", color=C["purple"], lsize=6.2, lx=9.55, ly=5.27)
    arrow(ax, 11.16, 5.46, 11.16, 3.14, "", color=C["purple"], ls="--")
    ax.text(11.16, 4.30, "publish\n/ apply", ha="center", va="center", fontsize=6.1, color=C["purple"],
            bbox={"facecolor": C["light_blue"], "edgecolor": "none", "pad": 1.2, "alpha": 0.96}, zorder=5)
    arrow(ax, 7.60, 3.48, 7.60, 3.14, "remote write", color=C["blue"], lsize=6.1, lx=7.60, ly=3.31)

    # --- Right gutter arrow (x = 11.44 .. 12.76) ---
    arrow(ax, 11.44, 2.38, 12.76, 6.08, "non-blocking\npush / drain", color=C["green"], lsize=6.2, lx=12.12, ly=4.32)

    # --- Inside Right ---
    arrow(ax, 14.32, 5.46, 14.32, 5.08, "", color=C["green"])
    arrow(ax, 14.72, 5.08, 14.72, 5.46, "", color=C["green"])
    arrow(ax, 14.52, 3.48, 14.52, 3.14, "send / poll", color=C["green"], lsize=6.3, lx=15.48, ly=3.31)

    for ext in ("pdf", "png"):
        p = out / f"fig1_architecture.{ext}"
        fig.savefig(p, bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {out / 'fig1_architecture.pdf'} and .png")


if __name__ == "__main__":
    main()
