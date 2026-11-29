#!/usr/bin/env python3
"""
frida_baseline_bench.py - Controlled head-to-head comparison of Vespera vs Frida 16.7.x
on the exact same Win32 60 Hz target (dummy_game.exe) and tick hook (dummy_game_tick).

Outputs:
  results/frida_vs_vespera_frame.csv      Part A: per-frame tick latency (p50/p95/p99/mean, 3 runs each)
  results/frida_vs_vespera_lifecycle.csv  Part B: 20-cycle attach/unload latency, survival & module removal
"""
from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import os
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import frida
import pandas as pd

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "out" / "build" / "msvc-x64-release" / "bin" / "Release"
RESULTS = ROOT / "results"

DUMMY_GAME = BIN / "dummy_game.exe"
INJECTOR = BIN / "vespera_injector.exe"
RUNTIME_DLL = BIN / "vespera_runtime.dll"
CPP_PLUGIN = BIN / "dummy_coop.dll"
LUA_SCRIPT = BIN / "dummy_coop.lua"

# Win32 Toolhelp32 module enumeration to objectively verify whether agent DLLs remain mapped
TH32CS_SNAPMODULE = 0x00000008
TH32CS_SNAPMODULE32 = 0x00000010
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value


class MODULEENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wt.DWORD),
        ("th32ModuleID", wt.DWORD),
        ("th32ProcessID", wt.DWORD),
        ("GlblcntUsage", wt.DWORD),
        ("ProccntUsage", wt.DWORD),
        ("modBaseAddr", ctypes.POINTER(ctypes.c_byte)),
        ("modBaseSize", wt.DWORD),
        ("hModule", wt.HMODULE),
        ("szModule", wt.WCHAR * 256),
        ("szExePath", wt.WCHAR * 260),
    ]


kernel32 = ctypes.windll.kernel32
kernel32.CreateToolhelp32Snapshot.restype = wt.HANDLE
kernel32.Module32FirstW.argtypes = [wt.HANDLE, ctypes.POINTER(MODULEENTRY32W)]
kernel32.Module32NextW.argtypes = [wt.HANDLE, ctypes.POINTER(MODULEENTRY32W)]


def list_loaded_modules(pid: int) -> list[str]:
    snap = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid)
    if snap == INVALID_HANDLE_VALUE or not snap:
        return []
    mods: list[str] = []
    try:
        me = MODULEENTRY32W()
        me.dwSize = ctypes.sizeof(MODULEENTRY32W)
        if kernel32.Module32FirstW(snap, ctypes.byref(me)):
            while True:
                mods.append(me.szModule.lower())
                if not kernel32.Module32NextW(snap, ctypes.byref(me)):
                    break
    finally:
        kernel32.CloseHandle(snap)
    return mods


def module_present(pid: int, substring: str) -> bool:
    sub = substring.lower()
    return any(sub in m for m in list_loaded_modules(pid))


def stop_dummy_game(proc: subprocess.Popen) -> None:
    if proc.poll() is not None:
        return
    try:
        ev = kernel32.OpenEventW(0x0002, False, f"Local\\DummyGameStop_{proc.pid}")
        if ev:
            kernel32.SetEvent(ev)
            kernel32.CloseHandle(ev)
        proc.wait(timeout=4)
    except Exception:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except Exception:
            proc.kill()


def write_vespera_ini(path: Path, port: int, adapter: str, rt_log: Path) -> None:
    script_line = (
        f"plugin_dll = {CPP_PLUGIN}" if adapter == "cpp" else f"lua_script = {LUA_SCRIPT}"
    )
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
        f"{script_line}\n"
        "[runtime]\n"
        f"log_file = {rt_log}\n"
        "enable_hotkey = false\n"
    )
    path.write_text(text, encoding="ascii")


FRIDA_SCRIPTS = {
    "frida_js_noop": r"""
const target = Module.getExportByName(null, 'dummy_game_tick');
let ticks = 0;
Interceptor.attach(target, {
  onEnter(args) {
    ticks++;
    if (ticks === 1) send('first_tick');
  }
});
""",
    "frida_js_read16": r"""
const m = Process.enumerateModules()[0];
const base = m.base;
const target = Module.getExportByName(null, 'dummy_game_tick');
const addrs = [];
for (let i = 0; i < 16; i++) addrs.push(base.add(i * 64));
let ticks = 0;
let sink = 0;
Interceptor.attach(target, {
  onEnter(args) {
    for (let i = 0; i < 16; i++) {
      sink = (sink + addrs[i].readU32()) | 0;
    }
    ticks++;
    if (ticks === 1) send('first_tick');
  }
});
""",
    "frida_js_saferead16": r"""
const m = Process.enumerateModules()[0];
const base = m.base;
const target = Module.getExportByName(null, 'dummy_game_tick');
const addrs = [];
for (let i = 0; i < 16; i++) addrs.push(base.add(i * 64));
let ticks = 0;
let sink = 0;
Interceptor.attach(target, {
  onEnter(args) {
    for (let i = 0; i < 16; i++) {
      const r = Process.findRangeByAddress(addrs[i]);
      if (r !== null && r.protection.indexOf('r') !== -1) {
        sink = (sink + addrs[i].readU32()) | 0;
      }
    }
    ticks++;
    if (ticks === 1) send('first_tick');
  }
});
""",
}


def run_part_a(work: Path, runs: int = 3) -> pd.DataFrame:
    modes = [
        "uninjected_baseline",
        "vespera_cpp",
        "vespera_lua",
        "frida_js_noop",
        "frida_js_read16",
        "frida_js_saferead16",
    ]
    rows = []
    port = 7850
    for mode in modes:
        print(f"[Part A] mode={mode} ({runs} runs)...")
        for r in range(1, runs + 1):
            metrics_csv = work / f"a_{mode}_r{r}.csv"
            game_log = work / f"a_{mode}_r{r}_game.log"
            rt_log = work / f"a_{mode}_r{r}_rt.log"
            ini_path = work / f"a_{mode}_r{r}.ini"
            env = os.environ.copy()
            if mode.startswith("vespera_"):
                adapter = "cpp" if mode == "vespera_cpp" else "lua"
                write_vespera_ini(ini_path, port, adapter, rt_log)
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
                    "--script-input",
                    "--duration-sec",
                    "9",
                    "--metrics-start-sec",
                    "2",
                    "--metrics-stop-sec",
                    "7",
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
            time.sleep(0.4)

            session = None
            script = None
            try:
                if mode.startswith("vespera_"):
                    res = subprocess.run(
                        [str(INJECTOR), "--pid", str(proc.pid), "--dll", str(RUNTIME_DLL)],
                        capture_output=True,
                        text=True,
                        check=True,
                    )
                    # wait until after metrics window (t=7.4s)
                    while time.perf_counter() - t0 < 7.4:
                        time.sleep(0.05)
                    subprocess.run(
                        [str(INJECTOR), "--pid", str(proc.pid), "--unload"],
                        capture_output=True,
                        text=True,
                        check=True,
                    )
                elif mode.startswith("frida_"):
                    first_tick = threading.Event()
                    session = frida.attach(proc.pid)
                    script = session.create_script(FRIDA_SCRIPTS[mode])
                    script.on(
                        "message",
                        lambda msg, _d: first_tick.set()
                        if msg.get("payload") == "first_tick"
                        else None,
                    )
                    script.load()
                    if not first_tick.wait(timeout=3.0):
                        raise RuntimeError(f"Frida {mode} did not fire first_tick")
                    while time.perf_counter() - t0 < 7.4:
                        time.sleep(0.05)
                    script.unload()
                    session.detach()
                    script = None
                    session = None

                proc.wait(timeout=10)
                if proc.returncode != 0:
                    raise RuntimeError(f"dummy_game exited with {proc.returncode}")
                df_m = pd.read_csv(metrics_csv)
                row = df_m.iloc[0].to_dict()
                row["mode"] = mode
                row["run"] = r
                row["frida_version"] = frida.__version__ if mode.startswith("frida_") else ""
                rows.append(row)
                print(
                    f"  run {r}: frames={int(row['frames'])} "
                    f"p50={row['tick_p50_us']:.2f}us p95={row['tick_p95_us']:.2f}us "
                    f"p99={row['tick_p99_us']:.2f}us mean={row['tick_mean_us']:.2f}us"
                )
            finally:
                if script is not None:
                    try:
                        script.unload()
                    except Exception:
                        pass
                if session is not None:
                    try:
                        session.detach()
                    except Exception:
                        pass
                stop_dummy_game(proc)

    return pd.DataFrame(rows)


def run_part_b(work: Path, cycles: int = 20) -> pd.DataFrame:
    rows = []

    # --- 1. Vespera 20-cycle alternating C++/Lua Clean Unload ---
    print(f"[Part B] Vespera {cycles}-cycle lifecycle stress...")
    game_log = work / "b_vespera_game.log"
    ini_path = work / "b_vespera.ini"
    rt_log = work / "b_vespera_rt.log"
    write_vespera_ini(ini_path, 7890, "cpp", rt_log)
    env = os.environ.copy()
    env["VESPERA_CONFIG"] = str(ini_path)
    proc = subprocess.Popen(
        [str(DUMMY_GAME), "--headless", "--role", "host", "--duration-sec", "180", "--log", str(game_log)],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(0.5)
    try:
        for c in range(1, cycles + 1):
            adapter = "cpp" if c % 2 == 1 else "lua"
            rt_log_c = work / f"b_vespera_c{c}.log"
            write_vespera_ini(ini_path, 7890 + c, adapter, rt_log_c)
            t_in0 = time.perf_counter()
            r_in = subprocess.run(
                [str(INJECTOR), "--pid", str(proc.pid), "--dll", str(RUNTIME_DLL)],
                capture_output=True,
                text=True,
            )
            if r_in.returncode != 0:
                raise RuntimeError(f"inject c={c} rc={r_in.returncode} out={r_in.stdout} err={r_in.stderr}")
            # wait for first frame callback
            deadline = time.perf_counter() + 5.0
            while time.perf_counter() < deadline:
                if rt_log_c.exists() and "first frame callback" in rt_log_c.read_text(errors="ignore"):
                    break
                time.sleep(0.01)
            attach_ms = (time.perf_counter() - t_in0) * 1000.0
            time.sleep(0.05)

            t_out0 = time.perf_counter()
            r_out = subprocess.run(
                [str(INJECTOR), "--pid", str(proc.pid), "--unload"],
                capture_output=True,
                text=True,
            )
            if r_out.returncode != 0:
                raise RuntimeError(f"unload c={c} rc={r_out.returncode} out={r_out.stdout} err={r_out.stderr}")
            detach_ms = (time.perf_counter() - t_out0) * 1000.0
            unloaded = 0 if module_present(proc.pid, "vespera_runtime.dll") else 1
            alive = 1 if proc.poll() is None else 0
            rows.append(
                {
                    "tool": "vespera",
                    "adapter": adapter,
                    "cycle": c,
                    "attach_ms": round(attach_ms, 3),
                    "detach_ms": round(detach_ms, 3),
                    "module_unloaded": unloaded,
                    "target_alive": alive,
                }
            )
    finally:
        stop_dummy_game(proc)

    # --- 2. Frida 20-cycle attach -> tick -> unload+detach ---
    print(f"[Part B] Frida {frida.__version__} {cycles}-cycle lifecycle stress...")
    game_log_f = work / "b_frida_game.log"
    proc_f = subprocess.Popen(
        [str(DUMMY_GAME), "--headless", "--role", "host", "--duration-sec", "180", "--log", str(game_log_f)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(0.5)
    try:
        for c in range(1, cycles + 1):
            first_tick = threading.Event()
            t_in0 = time.perf_counter()
            sess = frida.attach(proc_f.pid)
            sc = sess.create_script(FRIDA_SCRIPTS["frida_js_read16"])
            sc.on(
                "message",
                lambda msg, _d: first_tick.set() if msg.get("payload") == "first_tick" else None,
            )
            sc.load()
            first_tick.wait(timeout=5.0)
            attach_ms = (time.perf_counter() - t_in0) * 1000.0
            time.sleep(0.05)

            t_out0 = time.perf_counter()
            sc.unload()
            sess.detach()
            detach_ms = (time.perf_counter() - t_out0) * 1000.0
            time.sleep(0.05)
            unloaded = 0 if module_present(proc_f.pid, "frida-agent") else 1
            alive = 1 if proc_f.poll() is None else 0
            rows.append(
                {
                    "tool": f"frida_{frida.__version__}",
                    "adapter": "js_read16",
                    "cycle": c,
                    "attach_ms": round(attach_ms, 3),
                    "detach_ms": round(detach_ms, 3),
                    "module_unloaded": unloaded,
                    "target_alive": alive,
                }
            )
    finally:
        stop_dummy_game(proc_f)

    return pd.DataFrame(rows)


def main() -> int:
    only_b = "--only-b" in sys.argv
    RESULTS.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="vespera_frida_bench_") as tmp:
        work = Path(tmp)
        out_a = RESULTS / "frida_vs_vespera_frame.csv"
        if not only_b:
            df_a = run_part_a(work, runs=3)
            df_a.to_csv(out_a, index=False)
        else:
            df_a = pd.read_csv(out_a)

        df_b = run_part_b(work, cycles=20)
        out_b = RESULTS / "frida_vs_vespera_lifecycle.csv"
        df_b.to_csv(out_b, index=False)

    print("\n=== SUMMARY: Part A (Median across 3 runs) ===")
    summary_a = (
        df_a.groupby("mode", sort=False)[["tick_p50_us", "tick_p95_us", "tick_p99_us", "tick_mean_us"]]
        .median()
        .round(2)
    )
    print(summary_a.to_string())

    print("\n=== SUMMARY: Part B (20-cycle lifecycle) ===")
    for tool, g in df_b.groupby("tool", sort=False):
        print(
            f"  {tool:15s}: attach_p50={g['attach_ms'].median():.1f}ms "
            f"detach_p50={g['detach_ms'].median():.1f}ms "
            f"module_unloaded={int(g['module_unloaded'].sum())}/{len(g)} "
            f"target_alive={int(g['target_alive'].sum())}/{len(g)}"
        )
    print(f"\nWrote {out_a} and {out_b}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
