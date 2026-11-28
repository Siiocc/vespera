#!/usr/bin/env python3
"""Generate Fig. 1: Vespera system architecture & thread-isolation diagram."""
from __future__ import annotations

from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import FancyBboxPatch, FancyArrowPatch

C = {
    "blue": "#0072B2",
    "orange": "#E69F00",
    "green": "#009E73",
    "red": "#D55E00",
    "purple": "#CC79A7",
    "sky": "#56B4E9",
    "grey": "#7F7F7F",
    "bg_blue": "#EEF5FA",
    "bg_orange": "#FDF5E6",
    "bg_green": "#EDF7F3",
    "bg_purple": "#F9EFF5",
    "bg_grey": "#F4F5F7",
}

def setup_style() -> None:
    plt.rcParams.update({
        "figure.dpi": 100,
        "savefig.dpi": 300,
        "font.family": "serif",
        "font.serif": ["Times New Roman", "Times", "DejaVu Serif"],
        "pdf.fonttype": 42,
        "ps.fonttype": 42,
    })

def box(ax, x, y, w, h, title="", subtitle="", fc="white", ec="#333333", lw=0.9,
        title_size=7.8, sub_size=6.5, ls="-", radius=0.015, title_y=0.66):
    p = FancyBboxPatch(
        (x, y), w, h,
        boxstyle=f"round,pad=0.004,rounding_size={radius}",
        facecolor=fc, edgecolor=ec, linewidth=lw, linestyle=ls, zorder=2
    )
    ax.add_patch(p)
    if title and subtitle:
        ax.text(x + w / 2, y + h * title_y, title, ha="center", va="center",
                fontsize=title_size, fontweight="bold", color="#111111", zorder=3)
        ax.text(x + w / 2, y + h * (title_y - 0.34), subtitle, ha="center", va="center",
                fontsize=sub_size, color="#333333", zorder=3)
    elif title:
        ax.text(x + w / 2, y + h / 2, title, ha="center", va="center",
                fontsize=title_size, fontweight="bold", color="#111111", zorder=3)

def arrow(ax, x1, y1, x2, y2, label="", color="#222222", lw=1.0, ls="-",
          rad=0.0, lpos=(0, 0.025), size=6.2):
    a = FancyArrowPatch(
        (x1, y1), (x2, y2),
        arrowstyle="-|>,head_length=4.5,head_width=2.6",
        color=color, linewidth=lw, linestyle=ls,
        connectionstyle=f"arc3,rad={rad}", zorder=4
    )
    ax.add_patch(a)
    if label:
        mx, my = (x1 + x2) / 2 + lpos[0], (y1 + y2) / 2 + lpos[1]
        ax.text(mx, my, label, ha="center", va="center", fontsize=size,
                color=color, fontweight="bold",
                bbox=dict(boxstyle="round,pad=0.12", fc="white", ec="none", alpha=0.85),
                zorder=5)

def main() -> None:
    setup_style()
    fig, ax = plt.subplots(figsize=(7.16, 3.55))
    ax.set_xlim(0, 1.0)
    ax.set_ylim(0, 1.0)
    ax.axis("off")

    # Outer Host Process Boundary
    host = FancyBboxPatch((0.01, 0.16), 0.78, 0.81,
                          boxstyle="round,pad=0.004,rounding_size=0.015",
                          facecolor="#FAFBFD", edgecolor="#444444", linewidth=1.1, linestyle="--", zorder=1)
    ax.add_patch(host)
    ax.text(0.025, 0.948, "Target Host Process (Closed-Source 64-bit Game / Godot 4.3-stable)",
            ha="left", va="center", fontsize=8.0, fontweight="bold", color="#222222", zorder=3)

    # Game Thread Zone (Left)
    gt = FancyBboxPatch((0.025, 0.20), 0.45, 0.71,
                        boxstyle="round,pad=0.004,rounding_size=0.012",
                        facecolor=C["bg_blue"], edgecolor=C["blue"], linewidth=0.9, zorder=1)
    ax.add_patch(gt)
    ax.text(0.25, 0.888, "Game Thread (Non-Blocking, Frame-Time Bounded)",
            ha="center", va="center", fontsize=7.5, fontweight="bold", color=C["blue"], zorder=3)

    # 1. Hook & Frame Loop
    box(ax, 0.04, 0.73, 0.42, 0.125,
        title="vespera::hook  (SafetyHook + InFlightGuard)",
        subtitle="DX11 Present | OpenGL wglSwapBuffers | GenericTick | VTable",
        fc="white", ec=C["blue"], sub_size=5.8, title_y=0.67)

    # 2. Memory Probe
    box(ax, 0.04, 0.56, 0.42, 0.13,
        title="vespera::memory  (VAD Cache + SEH Re-arm)",
        subtitle="AVX2/SSE2 PatternScanner | PointerChain | MemoryWatcher",
        fc="white", ec=C["blue"], title_y=0.67)

    # 3. Script / Adapter
    box(ax, 0.04, 0.39, 0.42, 0.13,
        title="vespera::script  (IGameAdapter)",
        subtitle="C++ Plugin DLL (Shadow-Copy Reload) | Lua/Sol2 Sandbox",
        fc=C["bg_purple"], ec=C["purple"], title_y=0.67)

    # 4. StateSyncBus
    box(ax, 0.04, 0.22, 0.42, 0.13,
        title="vespera::net::StateSyncBus",
        subtitle="Dirty-Tracked KV Store | Epoch-Fenced SceneTransitionBarrier",
        fc=C["bg_green"], ec=C["green"], sub_size=5.8, title_y=0.67)

    arrow(ax, 0.25, 0.73, 0.25, 0.69, color=C["blue"])
    arrow(ax, 0.25, 0.56, 0.25, 0.52, color=C["blue"])
    arrow(ax, 0.25, 0.39, 0.25, 0.35, color=C["purple"])

    # Center: Lock-Free SPSC NetBridge
    nb = FancyBboxPatch((0.495, 0.20), 0.12, 0.71,
                        boxstyle="round,pad=0.004,rounding_size=0.012",
                        facecolor=C["bg_orange"], edgecolor=C["orange"], linewidth=0.9, zorder=1)
    ax.add_patch(nb)
    ax.text(0.555, 0.888, "NetBridge", ha="center", va="center",
            fontsize=7.5, fontweight="bold", color=C["red"], zorder=3)
    ax.text(0.555, 0.848, "(Lock-Free)", ha="center", va="center",
            fontsize=6.5, color=C["red"], zorder=3)

    box(ax, 0.505, 0.57, 0.10, 0.21,
        title="Outbound\nSPSC\nRing", subtitle="64B-aligned",
        fc="white", ec=C["orange"], title_size=7.0, sub_size=5.8, title_y=0.64)
    box(ax, 0.505, 0.27, 0.10, 0.21,
        title="Inbound\nSPSC\nRing", subtitle="Zero-mutex",
        fc="white", ec=C["orange"], title_size=7.0, sub_size=5.8, title_y=0.64)

    # Network Thread Zone (Right inside host)
    nt = FancyBboxPatch((0.635, 0.20), 0.14, 0.71,
                        boxstyle="round,pad=0.004,rounding_size=0.012",
                        facecolor=C["bg_green"], edgecolor=C["green"], linewidth=0.9, zorder=1)
    ax.add_patch(nt)
    ax.text(0.705, 0.888, "Network Thread", ha="center", va="center",
            fontsize=7.4, fontweight="bold", color=C["green"], zorder=3)
    ax.text(0.705, 0.848, "(Async Poll)", ha="center", va="center",
            fontsize=6.4, color=C["green"], zorder=3)

    box(ax, 0.645, 0.57, 0.12, 0.21,
        title="ITransport", subtitle="ENet (UDP)\nSteam P2P\nLoopback",
        fc="white", ec=C["green"], title_size=7.3, sub_size=6.1, title_y=0.73)
    box(ax, 0.645, 0.27, 0.12, 0.21,
        title="Impairment\n& Metrics", subtitle="Loss / Jitter\nRTT / Bytes",
        fc="white", ec=C["green"], title_size=7.0, sub_size=6.0, title_y=0.67)

    # Arrows across SPSC Bridge
    arrow(ax, 0.46, 0.30, 0.505, 0.65, color=C["orange"], lpos=(0, 0.04))
    arrow(ax, 0.605, 0.675, 0.645, 0.675, color=C["orange"])
    arrow(ax, 0.645, 0.375, 0.605, 0.375, color=C["green"])
    arrow(ax, 0.505, 0.35, 0.46, 0.27, color=C["green"])

    # External Remote Peers (Far Right)
    box(ax, 0.825, 0.53, 0.165, 0.28,
        title="Remote Peers", subtitle="Host / Client(s)\nUDP / Steam Relay\n(AppID 480)",
        fc=C["bg_grey"], ec="#444444", title_size=7.8, sub_size=6.4, title_y=0.72)
    arrow(ax, 0.765, 0.70, 0.825, 0.70, label="Packets", color=C["blue"], lpos=(0, 0.04))
    arrow(ax, 0.825, 0.62, 0.765, 0.62, color=C["green"])

    # Bottom: Lifecycle & Quiescent Clean Unload
    box(ax, 0.01, 0.015, 0.30, 0.11,
        title="vespera_injector.exe",
        subtitle="CreateRemoteThread(LoadLibraryW)\n-> DllMain Bootstrap Thread",
        fc=C["bg_grey"], ec="#555555", title_size=7.2, sub_size=5.6, title_y=0.72)
    box(ax, 0.34, 0.015, 0.65, 0.11,
        title="RuntimeContext & Quiescent Clean Unload",
        subtitle="1. Signal stop -> 2. Unload adapters -> 3. Wait InFlightGuard==0\n4. Restore hooks -> 5. Join NetThread -> 6. FreeLibraryAndExitThread",
        fc=C["bg_orange"], ec=C["red"], title_size=7.2, sub_size=5.6, title_y=0.72)

    arrow(ax, 0.16, 0.125, 0.16, 0.20, label="Inject", color="#444444", lpos=(0.045, 0))
    arrow(ax, 0.31, 0.070, 0.34, 0.070, color="#444444")
    arrow(ax, 0.665, 0.125, 0.665, 0.20, label="Quiesce & Detach", color=C["red"], ls="--", lpos=(0.095, 0))

    out_dir = Path(__file__).resolve().parent.parent / "paper" / "figures"
    out_dir.mkdir(parents=True, exist_ok=True)
    for ext in ("pdf", "png"):
        fig.savefig(out_dir / f"fig1_architecture.{ext}", bbox_inches="tight")
    plt.close(fig)
    print("wrote fig1_architecture.pdf / .png")

if __name__ == "__main__":
    main()
