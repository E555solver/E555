#!/usr/bin/env python3
"""solid_cpsat.py -- the most pieces a region can hold with NO broken edge, exactly (CP-SAT).

    python3 experiments/christmas_2026/solid_cpsat.py boards.csv out.csv [options]

For every board of boards.csv (any canonical E555 CSV: partial or complete), the
REGION is every empty cell, plus the placed cells that --region selects (their
pieces join the pool).  Each region cell either takes a pool piece or stays EMPTY;
every two placed neighbours must match and the frame rule holds (grey exactly on
the outward faces).  Every piece outside the region stays where it is.  CP-SAT
maximizes the number of pieces on the board, so an OPTIMAL line is a proof:
no break-free filling of that region holds more pieces.

  --region EXPR   python expression over r (row, bottom-up) and c (column) naming
                  placed cells to free as well, e.g. "r>=10 and (c<=4 or c>=11)"
                  (default: none, the empty cells only)
  --min N         ask only for boards with at least N pieces: much faster when the
                  answer is "no" (INFEASIBLE is then the proof), e.g. --min 249
  --time S        CP-SAT seconds per board (default 60)
  --workers W     CP-SAT workers (default 4; run several processes with 1 for a corpus)
  --keep_clue     never free the cell holding the centre clue (piece 138)
  --start N, --num N   input rows N.. (0-based data rows), at most N of them

Output: one line per board on stdout ("placed=K bound=B OPTIMAL ..." or
"INFEASIBLE"); boards found go to out.csv as "id_sK, K, pos[256], rot[256]"
(field 2 = pieces placed).  tools/E555_viewer.py shows them with their solid count.

Measured on the Dec 18/21 centre-block corpus (216 matched pieces, two 5x4 top corners
open): the 40-cell holes solve to optimality in 0.6 s (4 workers); with the 60-cell
halo (row 10 and columns 4 and 11 freed) in 26-170 s; the 80-cell top five rows did
not finish in 15 minutes.  See REPORT.md.
"""
import argparse
import collections
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "src" / "C_tail"))
import E555_ender as E                      # seed reader, frame rule, CSV helpers
from ortools.sat.python import cp_model

SEED = Path(__file__).resolve().parents[2] / "data" / "seed_Edge5.txt"


def build_and_solve(tiles, p, a):
    at = E.at_of(p.pos, p.rot)
    reg = {c for c in range(256) if at[c] is None}
    if a.region:
        reg |= {r * 16 + c for r in range(16) for c in range(16) if eval(a.region)}
    if a.keep_clue and p.pos[138] != E.CSV_UNPLACED:
        reg.discard(p.pos[138])
    fixed = {c: at[c] for c in range(256) if c not in reg and at[c] is not None}
    used = {ps[0] for ps in fixed.values()}
    pool = [q for q in range(256) if q not in used]
    fcol = {c: E.rotate_edges(tiles[ps[0]], ps[1]) for c, ps in fixed.items()}
    m = cp_model.CpModel()
    x = {}
    cell_l = collections.defaultdict(list)
    piece_l = collections.defaultdict(list)
    colterms = {c: [collections.defaultdict(list) for _ in range(4)] for c in reg}
    for c in sorted(reg):
        r, k = divmod(c, 16)
        cls = E.cell_class(c)
        for q in pool:
            if E.piece_class(tiles[q]) != cls:
                continue
            for s in range(4):
                o = E.rotate_edges(tiles[q], s)
                if not E.frame_rule_ok(r, k, o):
                    continue
                if any(E.neighbour(c, d) in fcol and fcol[E.neighbour(c, d)][(d + 2) % 4] != o[d]
                       for d in range(4)):
                    continue
                v = m.NewBoolVar("")
                x[c, q, s] = v
                cell_l[c].append(v)
                piece_l[q].append(v)
                for d in range(4):
                    colterms[c][d][o[d]].append(v)
    occ = {}
    for c in reg:
        occ[c] = m.NewBoolVar("")
        m.Add(sum(cell_l[c]) == occ[c]) if cell_l[c] else m.Add(occ[c] == 0)
    for lits in piece_l.values():
        m.AddAtMostOne(lits)
    lit_cache = {}

    def lit(c, d, k):                       # 1 iff cell c shows colour k on side d
        key = (c, d, k)
        if key not in lit_cache:
            ls = colterms[c][d].get(k, [])
            if not ls:
                lit_cache[key] = None
            elif len(ls) == 1:
                lit_cache[key] = ls[0]
            else:
                v = m.NewBoolVar("")
                m.Add(v == sum(ls))
                lit_cache[key] = v
        return lit_cache[key]

    for c in reg:
        for d in (0, 1):                    # each region-region junction once
            nb = E.neighbour(c, d)
            if nb < 0 or nb not in reg:
                continue
            db = (d + 2) % 4
            ka, kb = set(colterms[c][d]), set(colterms[nb][db])
            for k in ka:                    # c shows k and nb is occupied => nb shows k
                la, lb = lit(c, d, k), lit(nb, db, k)
                m.Add(la + occ[nb] <= 1) if lb is None else m.Add(la + occ[nb] - lb <= 1)
            for k in kb - ka:
                m.Add(lit(nb, db, k) + occ[c] <= 1)
    total = len(fixed) + sum(occ.values())
    if a.min:
        m.Add(total >= a.min)
    for (c, q, s), v in x.items():
        m.AddHint(v, 1 if at[c] == (q, s) else 0)
    m.Maximize(total)
    sv = cp_model.CpSolver()
    sv.parameters.num_workers = a.workers
    sv.parameters.max_time_in_seconds = a.time
    sv.parameters.random_seed = a.seed
    t0 = time.time()
    st = sv.Solve(m)
    wall = time.time() - t0
    if st not in (cp_model.OPTIMAL, cp_model.FEASIBLE):
        return None, sv.StatusName(st), wall, None
    new = [None] * 256
    for c, ps in fixed.items():
        new[c] = ps
    for (c, q, s), v in x.items():
        if sv.Value(v):
            new[c] = (q, s)
    return new, sv.StatusName(st), wall, int(sv.BestObjectiveBound())


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--region", default=None)
    ap.add_argument("--min", type=int, default=0)
    ap.add_argument("--time", type=float, default=60)
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--keep_clue", action="store_true")
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--num", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--seed_file", default=str(SEED))
    a = ap.parse_args()
    tiles = E.read_seed(a.seed_file)
    rows = [l for l in open(a.inp) if l.strip() and l[0] not in "#%"]
    rows = rows[a.start:(a.start + a.num) if a.num else None]
    with open(a.out, "a") as out:
        for i, line in enumerate(rows):
            p = E.parse_partial_line(line.split(","))
            new, st, wall, bound = build_and_solve(tiles, p, a)
            if new is None:
                print(f"{a.start + i} {p.config_id} {st} {wall:.1f}s", flush=True)
                continue
            pos, rot = E.posrot_of(new)
            n = sum(1 for c in new if c is not None)
            print(f"{a.start + i} {p.config_id} placed={n} bound={bound} {st} {wall:.1f}s", flush=True)
            out.write(",".join([f"{p.config_id}_s{n}", str(n)] + [str(v) for v in pos]
                               + [str(v) for v in rot]) + "\n")
            out.flush()


if __name__ == "__main__":
    main()
