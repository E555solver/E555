#!/usr/bin/env python3
"""ceiling.py -- a proven upper bound on the edges any completion of a centre-block partial can reach.

    python3 experiments/christmas_2026/ceiling.py partials.csv out.csv [--start N --num N]
        [--k0 4 --kmax 10 --time 20 --workers 1 --grow D]

A centre-block partial (rows 0..10 and columns 4..11 up to row 15, all matched) leaves
two 5 x 4 holes at the top corners. Each hole is solved alone, as a yes/no question to
CP-SAT: "can this hole be filled with at most k breaks?", for k = k0, k0+1, ... until
the answer is not a proof of "no". Each hole may take any piece off the board, so the
two holes do not compete for pieces: a relaxation. The body has no breaks, and every
junction a hole touches is counted in that hole (the holes never touch each other).
So any completion of the partial has at least lb(TL) + lb(TR) breaks, and

    ceiling = 480 - lb(TL) - lb(TR)

is a theorem about the partial, whatever the solver that finishes it.  Asking "<= k?"
is far faster than minimising: on a 465-partial the TL minimum was unproved after
60 s, while "<= 5?" came back INFEASIBLE in 0.9 s.

With --target T the two holes are then asked together, sharing the pieces, once per
split of the 480 - T breaks allowed (TL <= a, TR <= b, a + b = 480 - T, a >= lb(TL),
b >= lb(TR)).  Splits near a hole's minimum are tight and fast.  FOUND writes the
completion to --boards; BELOW means every split was refuted, a proof that the partial
cannot reach T; OPEN means some split ran out of time.  Rows: id, lb_TL, lb_TR,
ceiling, T, verdict (--from_ceiling reuses a scan of the same input instead of the climb).

Measured on the Dec 18/21 centre-block corpus: 5-10 s per partial on one worker; 77% of a
random sample has ceiling <= 465.  --target 466 on all 1,328 partials of screen or best
>= 462 whose ceiling allows 466 (plus the random sample's 23): 0 found, all refuted but 4;
a ceiling-466 split takes 4-30 s on one worker, ceilings 467-470 need 1-5 min on three.
--grow 1 lifts the 45 top partials' ceilings by about 2.5 (to 468-472) at 30-150 s per
partial, but its joint splits were still open after 10-15 min on 4 workers, even the
tightest.

--grow D frees D more rows below each hole and D more columns towards the centre (D <= 3,
so the holes never touch): with D = 1, row 10 and the centre block's outer columns join
the holes, 30 cells each, their pieces join the pool.  Any breaks left in the fixed body
(a complete board as input, say) are counted and taken off the ceiling and the budget.

Output rows: id, lb_TL, lb_TR, ceiling, status_TL, status_TR (status: the answer at
k = lb: EXACT means a fill with lb breaks exists, so lb is that hole's minimum; UNKNOWN
means the climb stopped on the time limit; CAP means kmax was refuted too).  Needs ortools.
"""
import argparse
import collections
import time
from pathlib import Path

from ortools.sat.python import cp_model

SEED = Path(__file__).resolve().parents[2] / "data" / "seed_Edge5.txt"
NB = ((1, 0), (0, 1), (-1, 0), (0, -1))      # side d = top, right, bottom, left -> (dr, dc)
HOLES = {"TL": [r * 16 + c for r in range(11, 16) for c in range(0, 4)],
         "TR": [r * 16 + c for r in range(11, 16) for c in range(12, 16)]}


def grown_holes(g):
    """The two holes with g more rows below and g more columns towards the centre."""
    return {"TL": [r * 16 + c for r in range(11 - g, 16) for c in range(0, 4 + g)],
            "TR": [r * 16 + c for r in range(11 - g, 16) for c in range(12 - g, 16)]}


def body_breaks(seed, at):
    """Mismatched junctions between two placed cells of at (cell -> (piece, spin))."""
    n = 0
    for c, (p, s) in at.items():
        r, k = divmod(c, 16)
        for d in (0, 1):                              # top and right: each junction once
            rr, kk = r + NB[d][0], k + NB[d][1]
            c2 = rr * 16 + kk
            if rr < 16 and kk < 16 and c2 in at:
                q, t = at[c2]
                n += seed[p][(d + s) % 4] != seed[q][(d + 2 + t) % 4]
    return n


def read_seed(path):
    return [tuple(int(v) for v in l.split()[-4:]) for l in open(path) if len(l.split()) >= 4]


class Hole:
    """The CP-SAT data of one hole: legal placements and the junctions it touches."""

    def __init__(self, seed, at, cells):
        col = lambda p, s, d: seed[p][(d + s) % 4]
        used = {p for p, _ in at.values()}
        pool = [p for p in range(256) if p not in used]
        kind = lambda p: sum(1 for x in seed[p] if x == 0)
        self.cells, self.place, self.junc = cells, [], []
        cs = set(cells)
        for c in cells:
            r, k = divmod(c, 16)
            ck = (r in (0, 15)) + (k in (0, 15))
            for p in pool:
                if kind(p) != ck:
                    continue
                for s in range(4):
                    o = [col(p, s, d) for d in range(4)]
                    if ((o[0] == 0) == (r == 15) and (o[1] == 0) == (k == 15)
                            and (o[2] == 0) == (r == 0) and (o[3] == 0) == (k == 0)):
                        self.place.append((c, p, o))
        for c in cells:
            r, k = divmod(c, 16)
            for d in range(4):
                rr, kk = r + NB[d][0], k + NB[d][1]
                if not (0 <= rr < 16 and 0 <= kk < 16):
                    continue
                c2 = rr * 16 + kk
                if c2 in cs:
                    if c2 > c:
                        self.junc.append((c, d, c2, (d + 2) % 4, None))
                elif c2 in at:
                    self.junc.append((c, d, None, None, col(at[c2][0], at[c2][1], (d + 2) % 4)))

    def add_to(self, m, by_piece, k):
        """Add this hole to model m (pieces shared through by_piece), at most k breaks."""
        x = [m.NewBoolVar("") for _ in self.place]
        by_cell = collections.defaultdict(list)
        show = collections.defaultdict(list)
        for v, (c, p, o) in zip(x, self.place):
            by_cell[c].append(v)
            by_piece[p].append(v)
            for d in range(4):
                if o[d]:
                    show[c, d, o[d]].append(v)
        for c in self.cells:
            m.AddExactlyOne(by_cell[c])
        L = {}
        for key, vs in show.items():
            b = m.NewBoolVar("")
            m.Add(b == sum(vs))
            L[key] = b
        matched = []
        for c, d, c2, d2, fixed in self.junc:
            if c2 is None:
                if (c, d, fixed) in L:
                    matched.append(L[c, d, fixed])
                continue
            ys = []
            for kc in range(1, 23):
                if (c, d, kc) in L and (c2, d2, kc) in L:
                    y = m.NewBoolVar("")
                    m.AddImplication(y, L[c, d, kc])
                    m.AddImplication(y, L[c2, d2, kc])
                    ys.append(y)
            if ys:
                mj = m.NewBoolVar("")
                m.Add(mj <= sum(ys))
                matched.append(mj)
        m.Add(sum(matched) >= len(self.junc) - k)
        self.matched = matched                        # the last model's, for an objective
        return x

    def feasible(self, k, time_limit, workers):
        """CP-SAT status name of 'this hole with at most k breaks'."""
        m = cp_model.CpModel()
        by_piece = collections.defaultdict(list)
        self.add_to(m, by_piece, k)
        for vs in by_piece.values():
            m.AddAtMostOne(vs)
        sol = cp_model.CpSolver()
        sol.parameters.max_time_in_seconds = time_limit
        sol.parameters.num_workers = workers
        return sol.StatusName(sol.Solve(m))


def joint(holes, limits, time_limit, workers):
    """Both holes in one model sharing the pieces, hole i with at most limits[i] breaks.
    Returns (status name, {cell: (piece, sides)} or None)."""
    m = cp_model.CpModel()
    by_piece = collections.defaultdict(list)
    xs = [h.add_to(m, by_piece, k) for h, k in zip(holes, limits)]
    # a pool exactly the holes' size must be used up: a stronger (and valid) model
    once = m.AddExactlyOne if len(by_piece) == sum(len(h.cells) for h in holes) else m.AddAtMostOne
    for vs in by_piece.values():
        once(vs)
    sol = cp_model.CpSolver()
    sol.parameters.max_time_in_seconds = time_limit
    sol.parameters.num_workers = workers
    st = sol.StatusName(sol.Solve(m))
    if st not in ("OPTIMAL", "FEASIBLE"):
        return st, None
    fill = {}
    for h, x in zip(holes, xs):
        for v, (c, p, o) in zip(x, h.place):
            if sol.Value(v):
                fill[c] = (p, o)
    return "FOUND", fill


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--num", type=int, default=0)
    ap.add_argument("--k0", type=int, default=4, help="first k asked per hole")
    ap.add_argument("--kmax", type=int, default=10, help="last k asked per hole")
    ap.add_argument("--time", type=float, default=20, help="seconds per CP-SAT call")
    ap.add_argument("--workers", type=int, default=1)
    ap.add_argument("--target", type=int, default=0,
                    help="then ask jointly, split by split, for a completion with this many edges")
    ap.add_argument("--joint_time", type=float, default=60, help="seconds per joint split")
    ap.add_argument("--from_ceiling", help="a ceiling CSV of this input (same rows): skip the climb")
    ap.add_argument("--boards", help="append the completions --target finds here")
    ap.add_argument("--grow", type=int, default=0, choices=range(4),
                    help="free D more rows below and columns beside each hole")
    ap.add_argument("--seed_file", default=str(SEED))
    a = ap.parse_args()
    seed = read_seed(a.seed_file)
    holes_at = grown_holes(a.grow)
    rows = [l for l in open(a.inp) if l.strip() and l[0] not in "#%"]
    rows = rows[a.start:a.start + a.num if a.num else None]
    out = open(a.out, "a")
    known = None
    if a.from_ceiling:
        known = [l.strip().split(",") for l in open(a.from_ceiling) if l.strip()]
        known = known[a.start:a.start + a.num if a.num else None]
    for i, line in enumerate(rows):
        f = [x.strip() for x in line.split(",")]
        v = [int(x) for x in f[-512:]]
        at = {v[p]: (p, v[256 + p]) for p in range(256) if v[p] != 999}
        for cells in holes_at.values():
            for c in cells:
                at.pop(c, None)
        fixed_breaks = body_breaks(seed, at)
        t0 = time.time()
        res = {}
        holes = {name: Hole(seed, at, cells) for name, cells in holes_at.items()}
        for name in holes_at:
            h = holes[name]
            if known:
                res[name] = (int(known[i][1 if name == "TL" else 2]), known[i][4 if name == "TL" else 5])
                continue
            k, st = a.k0, "CAP"
            while k <= a.kmax:
                st = h.feasible(k, a.time, a.workers)
                if st != "INFEASIBLE":
                    st = "EXACT" if st in ("OPTIMAL", "FEASIBLE") else st
                    break
                k += 1
            res[name] = (k, st if k <= a.kmax else "CAP")
        ceil = 480 - fixed_breaks - res["TL"][0] - res["TR"][0]
        body = f" body breaks {fixed_breaks}" if fixed_breaks else ""
        print(f"{a.start + i} {f[0]} TL>={res['TL'][0]} ({res['TL'][1]}) TR>={res['TR'][0]} "
              f"({res['TR'][1]}){body} ceiling<={ceil} {time.time() - t0:.1f}s", flush=True)
        if not a.target:
            out.write(f"{f[0]},{res['TL'][0]},{res['TR'][0]},{ceil},{res['TL'][1]},{res['TR'][1]}\n")
            out.flush()
            continue
        budget = 480 - a.target - fixed_breaks        # breaks allowed in the holes
        verdict = "BELOW"                             # every split refuted: ceiling < target
        for ta in range(res["TL"][0], budget - res["TR"][0] + 1):
            tb = budget - ta
            t1 = time.time()
            st, fill = joint([holes["TL"], holes["TR"]], (ta, tb), a.joint_time, a.workers)
            print(f"    joint TL<={ta} TR<={tb}: {st} {time.time() - t1:.1f}s", flush=True)
            if st == "FOUND":
                verdict = "FOUND"
                if a.boards:
                    pos, rot = v[:256], v[256:]
                    freed = set(holes_at["TL"]) | set(holes_at["TR"])
                    for p in range(256):
                        if pos[p] in freed:
                            pos[p] = 999
                    for c, (p, o) in fill.items():
                        pos[p] = c
                        rot[p] = next(s_ for s_ in range(4)
                                      if [seed[p][(d + s_) % 4] for d in range(4)] == list(o))
                    with open(a.boards, "a") as bf:
                        bf.write(",".join([f"{f[0]}_t{a.target}", str(a.target)]
                                          + [str(x) for x in pos + rot]) + "\n")
                break
            if st != "INFEASIBLE":
                verdict = "OPEN"
        out.write(f"{f[0]},{res['TL'][0]},{res['TR'][0]},{ceil},{a.target},{verdict}\n")
        out.flush()


if __name__ == "__main__":
    main()
