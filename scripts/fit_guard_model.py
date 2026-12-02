"""Zero-parameter interference model for negative-cached safe reads over a host guard page.

Model (Section "Concurrent Guard-Page Race" of the QRS paper). A host arms a one-shot
PAGE_GUARD tripwire once per period P. An observer read that lands on a cached span while the
page is armed consumes the guard ("encounter"); with probability m the host then probes inside
the re-arm window and misses its tripwire. With a negative-cache TTL of T, every encounter blocks
reads of the region for T, during which no further encounter can occur. Renewal argument:

    encounters per host cycle   e(T) = q / (1 + q T / P)
    reader availability         A(T) = A0 / (1 + q T / P)
    missed tripwires per cycle  M(T) = m e(T) = m q A(T) / A0

q (encounters per cycle), m (misses per encounter) and A0 (availability) are measured once at
TTL 0 for the same read pattern and period; the TTL > 0 rows are then predicted, not fitted.

    python scripts/fit_guard_model.py [--root .]   -> results/guard_model_fit.csv
"""
import argparse
import sys
from pathlib import Path

import pandas as pd

TTL_MS = {"vespera_cache_ttl1": 1.0, "vespera_cache_ttl10": 10.0, "vespera_cache_ttl100": 100.0}


def _fit_group(g: pd.DataFrame, period_ms: float) -> list[dict]:
    base = g[g.reader == "vespera_cache_ttl0"]
    if base.empty:
        return []
    q = base.reader_guard_faults.sum() / base.cycles.sum()
    m = base.tripwire_missed.sum() / max(base.reader_guard_faults.sum(), 1)
    a0 = base.reader_ok.sum() / base.reader_reads.sum()
    rows = []
    for reader, ttl in TTL_MS.items():
        s = g[g.reader == reader]
        if s.empty:
            continue
        x = q * ttl / period_ms
        rows.append(dict(period_ms=period_ms, reader=reader, ttl_ms=ttl, q=q, m=m, a0=a0, x=x,
                         pred_avail=a0 / (1 + x), meas_avail=s.reader_ok.sum() / s.reader_reads.sum(),
                         pred_miss=m * q / (1 + x), meas_miss=s.tripwire_missed.sum() / s.cycles.sum(),
                         cycles=int(s.cycles.sum())))
    return rows


def guard_model(root: Path) -> pd.DataFrame:
    rows = []
    sweep = pd.read_csv(root / "results" / "guard_period_sweep.csv")
    for p, g in sweep.groupby("period_ms"):
        for r in _fit_group(g, float(p)):
            rows.append(dict(r, experiment="period_sweep"))
    race = pd.read_csv(root / "results" / "guard_race_stress.csv")
    race = race[(race.readers == 4) & (race.pacing == "frame300")]
    if not race.empty:
        # Back-to-back toggling: the effective period is the measured mean host cycle.
        p_ms = 1e3 * race.elapsed_s.sum() / race.cycles.sum()
        for r in _fit_group(race, p_ms):
            rows.append(dict(r, experiment="adversarial_frame300"))
    return pd.DataFrame(rows)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    args = ap.parse_args()
    d = guard_model(args.root)
    if d.empty:
        print("no data", file=sys.stderr)
        return 1
    out = args.root / "results" / "guard_model_fit.csv"
    d.to_csv(out, index=False, float_format="%.6g")
    pd.set_option("display.width", 200)
    print(d[["experiment", "period_ms", "reader", "x", "pred_avail", "meas_avail", "pred_miss", "meas_miss",
             "cycles"]].to_string(index=False))
    print(f"wrote {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
