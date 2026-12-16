#!/usr/bin/env python3
"""
lgb_compare.py -- did the model beam do better? A paired comparison of arms.

An "arm" is one beamer run: a directory holding the run's log (log.txt) and its
--out_dir (out/), as run_round.sh lays them out. Arms that share --rng_seed,
--random_edges and --threads see the same border configurations in the same
order (rndb0l0, rndb0l1, rndb1l0, ...), so they can be PAIRED: configuration by
configuration, the only difference is the beam's score.

    python3 train/lgb_compare.py runs/r0/arm_hand runs/r0/arm_model
    python3 train/lgb_compare.py --labels hand,model,hybrid A B C --thresholds 452,454,456

Per arm (all configurations it ran):
  configurations, hours of beam+dive time (the per-configuration wall times),
  how many reached the stop row, extinction rows, stop-row boards found, boards
  written, and boards per hour at or above each threshold (read from the CSVs,
  whose second field is the fast-dive score).
Paired (configurations both arms ran, each arm against the first):
  reached the stop row, boards found and the configuration's best dive score:
  wins, losses, ties and an exact two-sided sign test over the pairs that moved.

Arms run for an equal --wall_time are compared on rates (per hour); the pairs
answer the other question, "on the same borders, which beam does better?".
Rank on survivors and on extinction depth, never on beam width (tests/compare_sweeps.py
makes the same point for --verbose logs).
"""
import argparse
import collections
import glob
import math
import os
import re

# The [sweep] line of a --random_edges run, one per configuration. Compact (the default):
#   [sweep] rndb3l0 died r11 wall=7.2s
#   [sweep] rndb3l1 beam: 4 boards | found=4 written=1 best=451 wall=7.7s
# and under --verbose:
#   [sweep] rndb0l1 died=11 width=417 reason=extinct wall=6.4s
#   [sweep] rndb0l0 filled=11 width=8 reason=stop_row emitted=8 written=7 wall=6.8s
# The compact line is printed in stages, so a warning can land inside it
# ("[sweep] rndb17l0[warn] ...", then " beam: 7 boards ..." on the next line):
# the continuation is joined back and the warning dropped.
HEAD = re.compile(r"^\[sweep\] (?P<id>rndb\d+l\d+)")
WALL = re.compile(r"wall=([\d.]+)s")
DIED = re.compile(r"died[ =]r?(\d+)")
NUM = {k: re.compile(r"\b%s=(-?\d+)" % k) for k in ("found", "emitted", "written", "best")}
STOP = re.compile(r"reached row (\d+)")


def sweep_lines(fh):
    """Yield (id, text) per configuration, with interrupted lines joined."""
    pend_id, pend = None, ""
    for line in fh:
        line = line.rstrip("\n")
        m = HEAD.match(line)
        if m:
            rest = line[m.end():]
            cut = rest.find("[")
            if cut >= 0:                       # another tool line cut in
                rest = rest[:cut]
            pend_id, pend = m.group("id"), rest
        elif pend_id and line.startswith(" "):
            pend += line
        else:
            continue
        if WALL.search(pend) or "skipped" in pend:
            yield pend_id, pend
            pend_id, pend = None, ""


def parse_log(path):
    cfgs = collections.OrderedDict()
    stop_row = None
    with open(path, encoding="utf-8", errors="replace") as fh:
        for cid, rest in sweep_lines(fh):
            if "skipped" in rest:
                continue
            d = DIED.search(rest)
            v = {k: rx.search(rest) for k, rx in NUM.items()}
            found = int(v["found"].group(1)) if v["found"] else int(v["emitted"].group(1)) if v["emitted"] else 0
            cfgs[cid] = {"wall": float(WALL.search(rest).group(1)),
                         "reached": d is None and ("beam:" in rest or "filled=" in rest),
                         "died": int(d.group(1)) if d else None, "found": found,
                         "written": int(v["written"].group(1)) if v["written"] else 0,
                         "best": int(v["best"].group(1)) if v["best"] else -1}
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if line.startswith("[sum] configs:"):
                s = STOP.search(line)
                if s:
                    stop_row = int(s.group(1))
    return cfgs, stop_row


def read_scores(out_dir):
    scores = []
    for f in sorted(glob.glob(os.path.join(out_dir, "*.csv"))):
        with open(f, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                if not line.strip() or line[0] in "#%":
                    continue
                parts = line.split(",", 2)
                try:
                    scores.append(int(parts[1]))
                except (IndexError, ValueError):
                    pass
    return scores


def sign_test(wins, losses):
    """Exact two-sided binomial test of wins vs losses (ties excluded)."""
    n = wins + losses
    if n == 0:
        return 1.0
    k = min(wins, losses)
    p = sum(math.comb(n, i) for i in range(k + 1)) / 2.0 ** n
    return min(1.0, 2.0 * p)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("arms", nargs="+", help="arm directories (log.txt + out/), the first is the reference")
    ap.add_argument("--labels", default=None, help="comma-separated arm names (default: directory names)")
    ap.add_argument("--thresholds", default="450,452,454,456", help="dive scores to count boards at or above")
    args = ap.parse_args()
    labels = args.labels.split(",") if args.labels else [os.path.basename(os.path.normpath(a)) for a in args.arms]
    if len(labels) != len(args.arms):
        raise SystemExit("--labels needs one name per arm")
    T = [int(t) for t in args.thresholds.split(",")]

    arms = []
    for a in args.arms:
        log = os.path.join(a, "log.txt") if os.path.isdir(a) else a
        cfgs, S = parse_log(log)
        scores = read_scores(os.path.join(os.path.dirname(log), "out"))
        arms.append((cfgs, S, scores))

    print("Per arm")
    w = max(len(l) for l in labels) + 2
    print("%-*s %6s %7s %10s %9s %9s %7s  %s" % (w, "arm", "configs", "hours", "reached", "found/h", "written",
                                                "best", "  ".join(">=%d/h" % t for t in T)))
    for lab, (cfgs, S, scores) in zip(labels, arms):
        n = len(cfgs)
        hours = sum(c["wall"] for c in cfgs.values()) / 3600.0
        reached = sum(c["reached"] for c in cfgs.values())
        found = sum(c["found"] for c in cfgs.values())
        best = max(scores) if scores else max([c["best"] for c in cfgs.values()] + [-1])
        rates = "  ".join("%7.1f" % (sum(s >= t for s in scores) / hours if hours else 0) for t in T)
        print("%-*s %6d %7.2f %5d (%2.0f%%) %9.0f %9d %7d  %s"
              % (w, lab, n, hours, reached, 100.0 * reached / max(1, n), found / hours if hours else 0,
                 len(scores), best, rates))
    print("\nExtinction rows (configurations whose beam emptied at that row)")
    for lab, (cfgs, S, _) in zip(labels, arms):
        h = collections.Counter(c["died"] for c in cfgs.values() if c["died"] is not None)
        print("  %-*s %s" % (w, lab, "  ".join("r%d:%d" % (r, h[r]) for r in sorted(h)) or "none"))

    ref_lab, (ref, _, _) = labels[0], arms[0]
    for lab, (cfgs, _, _) in zip(labels[1:], arms[1:]):
        common = [k for k in ref if k in cfgs]
        print("\nPaired: %s vs %s on %d common configurations" % (lab, ref_lab, len(common)))
        if not common:
            continue
        for name, key in (("reached the stop row", lambda c: int(c["reached"])),
                          ("stop-row boards found", lambda c: c["found"]),
                          ("best dive score", lambda c: c["best"]),
                          ("depth (stop row if reached)", lambda c: 99 if c["reached"] else (c["died"] or 0))):
            win = sum(key(cfgs[k]) > key(ref[k]) for k in common)
            loss = sum(key(cfgs[k]) < key(ref[k]) for k in common)
            print("  %-28s %s better %3d, worse %3d, tied %3d   sign test p = %.3g"
                  % (name, lab, win, loss, len(common) - win - loss, sign_test(win, loss)))


if __name__ == "__main__":
    main()
