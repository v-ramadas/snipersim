#!/usr/bin/env python3
"""Check a cachesim MSHR log (CACHESIM_MSHR_LOG=<prefix> -> <prefix>.<core>) against the MSHR rules.

Record: 5 x uint64 = now fs, start fs, latency fs (charged to the core, from now), 64B line, flags
(bit 0 write, bit 1 in-flight hit, bits 8+ served_by; served_by > 0 = miss). A miss holds an MSHR for
[start, now + latency). Checks use every miss of the core, also ones logged later (arrived out of time order).

  usage: check_mshr_log.py <prefix> [n_mshrs=10] [nowbs]   (nowbs: run had mshr_wait_before_start = false)
"""
import glob
import sys

import numpy as np
import pandas as pd


def busy_at(t, starts_sorted, ends_sorted):
    """Misses covering each t: start <= t < end."""
    return np.searchsorted(starts_sorted, t, side="right") - np.searchsorted(ends_sorted, t, side="right")


def check(path, n):
    rec = np.fromfile(path, dtype=np.uint64).reshape(-1, 5).astype(np.int64)
    if len(rec) == 0:
        return None
    now, start, lat, line, flags = rec.T
    end = now + lat
    served = flags >> 8
    is_miss = served > 0
    infl = (flags >> 1) & 1 == 1
    r = {"core": path.rsplit(".", 1)[1], "accesses": len(rec), "misses": int(is_miss.sum())}

    ms, me = start[is_miss], end[is_miss]
    # 1. occupancy over time never above n
    ev_t = np.concatenate([me, ms])
    ev_d = np.concatenate([-np.ones(len(me), np.int64), np.ones(len(ms), np.int64)])
    order = np.lexsort((ev_d, ev_t))            # at equal times ends (-1) before starts (+1): end exclusive
    occ = np.cumsum(ev_d[order])
    r["max_occupancy"] = int(occ.max())
    over = occ > n
    r["time_over_n_frac"] = 0.0
    if over.any():
        t_sorted = ev_t[order]
        dt = np.diff(t_sorted, append=t_sorted[-1])
        r["time_over_n_frac"] = float(dt[over].sum() / max(1, t_sorted[-1] - t_sorted[0]))
    # 2. no access starts before it issues
    r["start_before_now"] = int((start < now).sum())
    # 3. a miss waits only if n MSHRs are busy when it issues (counting every other miss)
    ss, es = np.sort(ms), np.sort(me)
    waited = is_miss & (start > now)
    b = busy_at(now[waited], ss, es)
    r["waits"] = int(waited.sum())
    r["waits_without_n_busy"] = int((b < n).sum())
    # a miss that did not wait although n were busy (missed history / out of order)
    nowait = is_miss & (start == now)
    b2 = busy_at(now[nowait], ss, es) - 1      # minus itself (it covers now)
    r["no_wait_but_n_busy"] = int((b2 >= n).sum())

    # 4./5. hits against misses of the same line: latest-started miss of the line with start <= now
    df = pd.DataFrame({"now": now, "lat": lat, "line": line, "miss": is_miss, "infl": infl, "write": flags & 1 == 1})
    misses = pd.DataFrame({"start": ms, "mend": me, "line": line[is_miss]}).sort_values("start")
    hits = df[~df.miss].sort_values("now")
    j = pd.merge_asof(hits, misses, left_on="now", right_on="start", by="line", direction="backward")
    covered = j.mend.notna() & (j.now < j.mend)
    true_wait = np.where(covered, j.mend - j.now, 0)
    charged = j.lat.values
    # corner 1: a hit issued before a later-starting miss of its line (the next miss of the line after now), with
    # no miss of the line covering now: its data arrives with that (MSHR-delayed) miss. Charged with
    # mshr_wait_before_start = true (the default); within 1 us so that unrelated later misses do not count.
    jf = pd.merge_asof(hits, misses, left_on="now", right_on="start", by="line", direction="forward")
    before = (jf.start.notna() & ~covered.values & (jf.start - jf.now < 1_000_000_000)).values
    r["hit_before_start"] = int(before.sum())
    r["hit_before_start_ns"] = float((jf.mend - jf.now)[before].sum() / 1e6)
    wbs = len(sys.argv) <= 3 or sys.argv[3] != "nowbs"
    if wbs:
        true_wait = np.where(before, (jf.mend - jf.now).fillna(0).values, true_wait)
    r["inflight_hits_logged"] = int(j.infl.sum())
    r["inflight_charged_wrong"] = int((j.infl.values & (np.abs(charged - true_wait) > 0)).sum())
    under = (true_wait > 0) & (charged < true_wait)
    r["hits_undercharged"] = int(under.sum())
    r["undercharged_ns"] = float((true_wait - charged)[under].sum() / 1e6)
    r["inflight_charged_ns"] = float(charged[j.infl.values].sum() / 1e6)
    # corner 6: a miss to a line whose earlier miss still covers its start
    mm = misses.reset_index(drop=True)
    prev = mm.groupby("line").mend.shift(1)
    r["double_miss"] = int((prev.notna() & (mm.start < prev)).sum())
    r["outoforder"] = int((np.diff(now) < 0).sum())
    return r


def main():
    prefix = sys.argv[1]
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 10
    rows = [check(p, n) for p in sorted(glob.glob(prefix + ".*"), key=lambda p: int(p.rsplit(".", 1)[1]))]
    rows = [r for r in rows if r]
    df = pd.DataFrame(rows).set_index("core")
    pd.set_option("display.width", 250)
    print(df.T.to_string())
    bad = df[(df.start_before_now > 0) | (df.waits_without_n_busy > 0) | (df.inflight_charged_wrong > 0)]
    print("RULES OK" if bad.empty else "RULE VIOLATIONS in cores " + ",".join(bad.index))


if __name__ == "__main__":
    main()
