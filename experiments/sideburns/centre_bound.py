#!/usr/bin/env python3
"""centre_bound.py -- how good can the open block of a board ever be, with the rest fixed (CP-SAT).

    python3 experiments/sideburns_elite/centre_bound.py boards.csv out.csv [options]

For every board (complete or partial), the REGION (default the centre block a
`--sideburns 3 --stop_row 10` board leaves open: rows 11-15, columns 3-12) is
lifted; every other piece stays.  The region takes the pieces not placed outside
it.  Breaks between two fixed pieces are counted as they are ("body breaks").

Exact mode (default) asks CP-SAT yes/no questions, "can the region be filled with
at most k breaks?", which it answers far faster than it minimises:
  1. k = the board's own region breaks - 1 (the incumbent is the hint):
     FOUND is a better board (written to --boards, asked again one lower);
     INFEASIBLE proves the board optimal for its body;
  2. if that times out, k climbs from --k0 until an answer is not INFEASIBLE:
     lb = 1 + the largest k proved INFEASIBLE.
  ceiling = 480 - body breaks - lb is a theorem: no completion of that body beats it.

--parts N: a fast, weaker bound.  The region is cut into N vertical strips; each
strip is solved alone, may take any free piece, and the junctions between strips
are not counted.  The sum of the strips' minima is still a valid lower bound.

--target T asks only "a board of T edges?" (FOUND / BELOW / OPEN).

Output rows: id, score, body_breaks, region_breaks, lb, status, ceiling
(status EXACT: lb is the region's minimum; LB: a bound only; FOUND: improved).
Needs ortools.  Measured: see REPORT.md.
"""
import argparse
import collections
import time
from pathlib import Path

from ortools.sat.python import cp_model

SEED = Path(__file__).resolve().parents[2] / "data" / "seed_Edge5.txt"
NB = ((1, 0), (0, 1), (-1, 0), (0, -1))      # side d = top, right, bottom, left -> (dr, dc)


def read_seed(path):
    return [tuple(int(v) for v in l.split()[-4:]) for l in open(path) if len(l.split()) >= 4]


def breaks_between(seed, at, cells=None):
    """Mismatched junctions between placed cells (both in cells, if given)."""
    n = 0
    for c, (p, s) in at.items():
        r, k = divmod(c, 16)
        for d in (0, 1):
            rr, kk = r + NB[d][0], k + NB[d][1]
            c2 = rr * 16 + kk
            if rr < 16 and kk < 16 and c2 in at and (cells is None or (c in cells and c2 in cells)):
                q, t = at[c2]
                n += seed[p][(d + s) % 4] != seed[q][(d + 2 + t) % 4]
    return n


def region_breaks(seed, full, region):
    """Breaks on junctions that touch the region (inside it or to its rim)."""
    n = 0
    for c in region:
        if c not in full:
            continue
        r, k = divmod(c, 16)
        for d in range(4):
            rr, kk = r + NB[d][0], k + NB[d][1]
            c2 = rr * 16 + kk
            if not (0 <= rr < 16 and 0 <= kk < 16) or c2 not in full or (c2 in region and c2 < c):
                continue
            p, s = full[c]
            q, t = full[c2]
            n += seed[p][(d + s) % 4] != seed[q][(d + 2 + t) % 4]
    return n


class Region:
    """Legal placements of the free pieces on cells, and the junctions those cells touch."""

    def __init__(self, seed, body, cells, pool):
        col = lambda p, s, d: seed[p][(d + s) % 4]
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
                    o = tuple(col(p, s, d) for d in range(4))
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
                elif c2 in body:
                    self.junc.append((c, d, None, None, col(body[c2][0], body[c2][1], (d + 2) % 4)))

    def ask(self, k, exact_pool, time_limit, workers, hint=None):
        """'At most k breaks?' -> (status, {cell: (piece, sides)} or None)."""
        m = cp_model.CpModel()
        x = [m.NewBoolVar("") for _ in self.place]
        by_cell, by_piece, show = (collections.defaultdict(list) for _ in range(3))
        for v, (c, p, o) in zip(x, self.place):
            by_cell[c].append(v)
            by_piece[p].append(v)
            for d in range(4):
                if o[d]:
                    show[c, d, o[d]].append(v)
        for c in self.cells:
            m.AddExactlyOne(by_cell[c])
        for vs in by_piece.values():
            (m.AddExactlyOne if exact_pool else m.AddAtMostOne)(vs)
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
        if hint:
            for v, (c, p, o) in zip(x, self.place):
                m.AddHint(v, hint.get(c) == (p, o))
        sol = cp_model.CpSolver()
        sol.parameters.max_time_in_seconds = time_limit
        sol.parameters.num_workers = workers
        st = sol.StatusName(sol.Solve(m))
        if st not in ("OPTIMAL", "FEASIBLE"):
            return st, None
        return "FOUND", {c: (p, o) for v, (c, p, o) in zip(x, self.place) if sol.Value(v)}

    def climb(self, k0, kmax, exact_pool, time_limit, workers):
        """lb = 1 + the largest k proved INFEASIBLE (0 if none); EXACT if a fill with lb exists."""
        lb = 0
        for k in range(k0, kmax + 1):
            st, _ = self.ask(k, exact_pool, time_limit, workers)
            if st != "INFEASIBLE":
                return lb, ("EXACT" if st == "FOUND" and k == lb else "LB")
            lb = k + 1
        return lb, "LB"


def board_row(seed, ident, score, full):
    pos, rot = [999] * 256, [0] * 256
    for c, (p, s) in full.items():
        pos[p], rot[p] = c, s
    return ",".join([ident, str(score)] + [str(v) for v in pos + rot]) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--region", default="r>=11 and 3<=c<=12",
                    help="python expression over r (row, bottom-up) and c (column)")
    ap.add_argument("--parts", type=int, default=1, help="vertical strips solved alone (fast bound)")
    ap.add_argument("--k0", type=int, default=0, help="first k of the climb (a bound needs k0-1 proved)")
    ap.add_argument("--kmax", type=int, default=30)
    ap.add_argument("--time", type=float, default=60, help="seconds per CP-SAT call")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--target", type=int, default=0, help="ask only for a board of this many edges")
    ap.add_argument("--boards", help="append better boards (FOUND) here")
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--num", type=int, default=0)
    ap.add_argument("--seed_file", default=str(SEED))
    a = ap.parse_args()
    seed = read_seed(a.seed_file)
    region = sorted(r * 16 + c for r in range(16) for c in range(16) if eval(a.region, {}, {"r": r, "c": c}))
    rset = set(region)
    rows = [l for l in open(a.inp) if l.strip() and l[0] not in "#%"]
    rows = rows[a.start:a.start + a.num if a.num else None]
    out = open(a.out, "a")
    for i, line in enumerate(rows):
        f = [x.strip() for x in line.split(",")]
        v = [int(x) for x in f[-512:]]
        full = {v[p]: (p, v[256 + p]) for p in range(256) if v[p] != 999}
        body = {c: ps for c, ps in full.items() if c not in rset}
        used = {p for p, _ in body.values()}
        pool = [p for p in range(256) if p not in used]
        exact_pool = len(pool) == len(region)
        bb = breaks_between(seed, body)
        rb = region_breaks(seed, full, rset) if len(full) == 256 else -1
        score = 480 - bb - rb if rb >= 0 else int(f[1])
        t0 = time.time()
        if a.parts > 1:
            cols = sorted({c % 16 for c in region})
            n = len(cols)
            lb, sts = 0, []
            for j in range(a.parts):
                part = set(cols[j * n // a.parts:(j + 1) * n // a.parts])
                cells = [c for c in region if c % 16 in part]
                k, st = Region(seed, body, cells, pool).climb(0, a.kmax, False, a.time, a.workers)
                lb += k
                sts.append(st)
            status = "LB" if lb < rb or "LB" in sts else "EXACT"
        else:
            R = Region(seed, body, region, pool)
            hint = {c: (p, tuple(seed[p][(d + s) % 4] for d in range(4))) for c, (p, s) in full.items() if c in rset}
            if a.target:
                st, fill = R.ask(480 - a.target - bb, exact_pool, a.time, a.workers, hint)
                status = {"FOUND": "FOUND", "INFEASIBLE": "BELOW"}.get(st, "OPEN")
                lb = 480 - a.target - bb if status != "BELOW" else 480 - a.target - bb + 1
                if fill and a.boards:
                    _write_fill(seed, a.boards, f[0], a.target, body, fill)
            else:
                lb, status, k = None, None, (rb - 1 if rb > 0 else -1)
                while k >= 0:                                 # 1. can the board be beaten?
                    st, fill = R.ask(k, exact_pool, a.time, a.workers, hint)
                    print(f"    <= {k} breaks: {st} {time.time() - t0:.1f}s", flush=True)
                    if st == "INFEASIBLE":
                        lb, status = k + 1, ("EXACT" if status is None else "FOUND")
                        break
                    if st != "FOUND":
                        break
                    status = "FOUND"
                    if a.boards:
                        _write_fill(seed, a.boards, f[0], 480 - bb - k, body, fill)
                    hint, k = fill, k - 1
                if lb is None:                                # 2. else a lower bound
                    top = (k if status == "FOUND" else rb - 1) if rb > 0 else a.kmax
                    lb, st2 = R.climb(a.k0, top, exact_pool, a.time, a.workers)
                    status = status or ("EXACT" if st2 == "EXACT" or lb >= rb > 0 else "LB")
        ceil = 480 - bb - lb
        print(f"{a.start + i} {f[0]} score {score} body breaks {bb} region breaks {rb} lb {lb} "
              f"{status} ceiling<={ceil} {time.time() - t0:.1f}s", flush=True)
        out.write(f"{f[0]},{score},{bb},{rb},{lb},{status},{ceil}\n")
        out.flush()


def _write_fill(seed, path, ident, score, body, fill):
    full = dict(body)
    for c, (p, o) in fill.items():
        full[c] = (p, next(s for s in range(4) if tuple(seed[p][(d + s) % 4] for d in range(4)) == o))
    with open(path, "a") as bf:
        bf.write(board_row(seed, f"{ident}_cb{score}", score, full))


if __name__ == "__main__":
    main()
