#!/usr/bin/env python3
"""
frida_equiv16_bench.py - Strictly equivalent 16x uint32 read-only workload
comparison (Vespera Lua safe-read vs Frida 16.7.19 raw / try-catch /
cached-range / live-range-checked reads)
across 10 independent 60 Hz processes, with 95% bootstrap CI and exact two-sided Mann-Whitney U.

Output:
  results/frida_vs_vespera_equiv16.csv
"""
from __future__ import annotations

import math
import os
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import frida
import numpy as np
import pandas as pd

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "out" / "build" / "msvc-x64-release" / "bin" / "Release"
RESULTS = ROOT / "results"
DUMMY_GAME = BIN / "dummy_game.exe"
INJECTOR = BIN / "vespera_injector.exe"
RUNTIME_DLL = BIN / "vespera_runtime.dll"
LUA_READ16 = ROOT / "tests" / "fixtures" / "read16_probe.lua"

sys.path.insert(0, str(ROOT))
from tests.frida_baseline_bench import stop_dummy_game  # noqa: E402


def write_read16_ini(path: Path, port: int, rt_log: Path) -> None:
    text = (
        "[net]\n"
        "backend = enet\n"
        "role = host\n"
        "bind_address = 127.0.0.1\n"
        f"port = {port}\n"
        "transition_timeout_ms = 5000\n"
        "[hook]\n"
        "hook_mode = generic_tick\n"
        "hook_symbol = dummy_game_tick\n"
        "[script]\n"
        f"lua_script = {LUA_READ16}\n"
        "[runtime]\n"
        f"log_file = {rt_log}\n"
        "enable_hotkey = false\n"
    )
    path.write_text(text, encoding="ascii")


# All Frida modes read the same 16 addresses as read16_probe.lua: the anchor
# found by the identical byte signature, plus i*64. The scan runs once at load.
_FRIDA_PRELUDE = r"""
const m = Process.getModuleByName('dummy_game.exe');
const hits = Memory.scanSync(m.base, m.size, '56 53 50 2D 44 55 4D 4D 59 2D 41 4E 43 48 A5 5A');
if (hits.length === 0) throw new Error('anchor signature not found');
const anchor = hits[0].address;
const target = Module.getExportByName(null, 'dummy_game_tick');
const addrs = [];
for (let i = 0; i < 16; i++) addrs.push(anchor.add(i * 64));
let ticks = 0, sink = 0;
"""

FRIDA_EQUIV_SCRIPTS = {
    # readU32() raises a JS exception on access violation; unguarded here.
    "frida_js_read16": _FRIDA_PRELUDE + r"""
Interceptor.attach(target, {
  onEnter() {
    let acc = 0;
    for (let i = 0; i < 16; i++) acc = (acc + addrs[i].readU32()) | 0;
    sink = acc;
    if (++ticks === 1) send('first_tick');
  }
});
""",
    # Fault-tolerant: each read wrapped in try/catch (Frida's own fault guard).
    "frida_js_trycatch16": _FRIDA_PRELUDE + r"""
Interceptor.attach(target, {
  onEnter() {
    let acc = 0;
    for (let i = 0; i < 16; i++) {
      try { acc = (acc + addrs[i].readU32()) | 0; } catch (e) { }
    }
    sink = acc;
    if (++ticks === 1) send('first_tick');
  }
});
""",
    # Range cache: protection queried once per address at load, bounds checked per read.
    # Mirrors Vespera's VAD-region cache but never revalidates (stale after VirtualFree).
    "frida_js_cachedrange16": _FRIDA_PRELUDE + r"""
const ranges = addrs.map(a => Process.findRangeByAddress(a));
Interceptor.attach(target, {
  onEnter() {
    let acc = 0;
    for (let i = 0; i < 16; i++) {
      const r = ranges[i];
      if (r !== null && r.protection.indexOf('r') !== -1 &&
          addrs[i].compare(r.base) >= 0 && addrs[i].add(4).compare(r.base.add(r.size)) <= 0) {
        try { acc = (acc + addrs[i].readU32()) | 0; } catch (e) { }
      }
    }
    sink = acc;
    if (++ticks === 1) send('first_tick');
  }
});
""",
    # Per-read live range query (strongest freshness, highest cost).
    "frida_js_saferead16": _FRIDA_PRELUDE + r"""
Interceptor.attach(target, {
  onEnter() {
    let acc = 0;
    for (let i = 0; i < 16; i++) {
      const r = Process.findRangeByAddress(addrs[i]);
      if (r !== null && r.protection.indexOf('r') !== -1) acc = (acc + addrs[i].readU32()) | 0;
    }
    sink = acc;
    if (++ticks === 1) send('first_tick');
  }
});
""",
}


def mann_whitney_u_and_cliffs_delta(x: np.ndarray, y: np.ndarray) -> tuple[float, float, float]:
    """Two-sided exact Mann-Whitney U (falls back to asymptotic on ties) and Cliff's delta."""
    from scipy.stats import mannwhitneyu

    x = np.asarray(x, dtype=float)
    y = np.asarray(y, dtype=float)
    gt = sum(1 for a in x for b in y if a > b)
    lt = sum(1 for a in x for b in y if a < b)
    delta = (gt - lt) / (len(x) * len(y))
    tied = len(np.unique(np.concatenate([x, y]))) < len(x) + len(y)
    res = mannwhitneyu(x, y, alternative="two-sided", method="asymptotic" if tied else "exact")
    u = min(res.statistic, len(x) * len(y) - res.statistic)
    return float(u), float(res.pvalue), delta


def boot_ci(arr: np.ndarray, n: int = 2000) -> tuple[float, float]:
    rng = np.random.default_rng(42)
    arr = np.asarray(arr, dtype=float)
    meds = [np.median(rng.choice(arr, size=len(arr), replace=True)) for _ in range(n)]
    lo, hi = np.percentile(meds, [2.5, 97.5])
    return float(lo), float(hi)


def main() -> int:
    runs = 10
    modes = [
        "uninjected_baseline",
        "vespera_lua_saferead16",
        "frida_js_read16",
        "frida_js_trycatch16",
        "frida_js_cachedrange16",
        "frida_js_saferead16",
    ]
    rows = []
    port = 7950
    with tempfile.TemporaryDirectory(prefix="vespera_equiv16_") as tmp:
        work = Path(tmp)
        for mode in modes:
            print(f"[Equiv16] mode={mode} ({runs} runs)...")
            for r in range(1, runs + 1):
                metrics_csv = work / f"{mode}_r{r}.csv"
                game_log = work / f"{mode}_r{r}_game.log"
                rt_log = work / f"{mode}_r{r}_rt.log"
                ini_path = work / f"{mode}_r{r}.ini"
                env = os.environ.copy()
                if mode == "vespera_lua_saferead16":
                    write_read16_ini(ini_path, port, rt_log)
                    port += 1
                    env["VESPERA_CONFIG"] = str(ini_path)
                else:
                    env.pop("VESPERA_CONFIG", None)

                proc = subprocess.Popen(
                    [
                        str(DUMMY_GAME),
                        "--headless",
                        "--role",
                        "host",
                        "--duration-sec",
                        "5",
                        "--metrics-start-sec",
                        "1",
                        "--metrics-stop-sec",
                        "4",
                        "--metrics-csv",
                        str(metrics_csv),
                        "--log",
                        str(game_log),
                    ],
                    env=env,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                t0 = time.perf_counter()
                time.sleep(0.3)
                sess = None
                sc = None
                try:
                    if mode == "vespera_lua_saferead16":
                        subprocess.run(
                            [str(INJECTOR), "--pid", str(proc.pid), "--dll", str(RUNTIME_DLL)],
                            capture_output=True,
                            text=True,
                            check=True,
                        )
                        while time.perf_counter() - t0 < 4.3:
                            time.sleep(0.05)
                        subprocess.run(
                            [str(INJECTOR), "--pid", str(proc.pid), "--unload"],
                            capture_output=True,
                            text=True,
                            check=True,
                        )
                    elif mode.startswith("frida_"):
                        ev = threading.Event()
                        sess = frida.attach(proc.pid)
                        sc = sess.create_script(FRIDA_EQUIV_SCRIPTS[mode])
                        sc.on("message", lambda m, _d: ev.set() if m.get("payload") == "first_tick" else None)
                        sc.load()
                        if not ev.wait(timeout=3.0):
                            raise RuntimeError(f"Frida {mode} timeout")
                        while time.perf_counter() - t0 < 4.3:
                            time.sleep(0.05)
                        sc.unload()
                        sess.detach()
                        sc = None
                        sess = None

                    proc.wait(timeout=8)
                    df_m = pd.read_csv(metrics_csv)
                    row = df_m.iloc[0].to_dict()
                    row["mode"] = mode
                    row["run"] = r
                    rows.append(row)
                finally:
                    if sc is not None:
                        try:
                            sc.unload()
                        except Exception:
                            pass
                    if sess is not None:
                        try:
                            sess.detach()
                        except Exception:
                            pass
                    stop_dummy_game(proc)

    df = pd.DataFrame(rows)
    out = RESULTS / "frida_vs_vespera_equiv16.csv"
    df.to_csv(out, index=False)

    print("\n=== STRICTLY EQUIVALENT 16-READ SUMMARY (n=10 runs each) ===")
    v_p50 = df[df["mode"] == "vespera_lua_saferead16"]["tick_p50_us"].values
    for mode in modes:
        arr = df[df["mode"] == mode]["tick_p50_us"].values
        arr99 = df[df["mode"] == mode]["tick_p99_us"].values
        lo, hi = boot_ci(arr)
        extra = ""
        if mode.startswith("frida_"):
            u, p, d = mann_whitney_u_and_cliffs_delta(arr, v_p50)
            extra = f" | vs Vespera: {np.median(arr)/np.median(v_p50):.2f}x slower, U={u:.1f}, p={p:.2e}, Cliff_d={d:+.2f}"
        print(
            f"  {mode:24s}: p50_med={np.median(arr):7.2f}us 95%CI=[{lo:7.2f}, {hi:7.2f}] "
            f"p99_med={np.median(arr99):7.2f}us{extra}"
        )
    print(f"Wrote {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
