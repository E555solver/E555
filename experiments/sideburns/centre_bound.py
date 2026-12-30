#!/usr/bin/env python3
"""centre_bound.py -- how good can a region of a board ever be, with the rest fixed (CP-SAT).

    python3 experiments/sideburns/centre_bound.py boards.csv out.csv [options]

For every board (complete or partial) the region is lifted; every other piece stays.
  --region box:R0-R1,C0-C1  rows R0..R1, columns C0..C1 (row 0 = bottom; single values
                            allowed).  Default box:11-15,3-12: the block a --sideburns 3
                            --stop_row 10 board leaves open (--sideburns K --stop_row S:
                            box:S+1-15,K-(15-K)).
  --region auto             per board: the cells of every break and every empty cell, plus
                            --halo D rings of their neighbours (default 1), as the topper's
                            --solid --halo.
  --holes FILE              a 16x16 0/1 mask, first line = row 0 (the topper's format).
Empty cells always join the region and clue pieces already on their clue cell stay, so the
region takes exactly the pieces not placed outside it.  Breaks between two fixed pieces are
the body breaks, and ceiling = 480 - body breaks - lb bounds every completion of the rest.

Every question is "can the region be filled with at most k breaks?", which CP-SAT answers
far faster than it minimises:
  default     k = the board's region breaks - 1, the board as hint.  FOUND writes the better
              board to --boards and asks one lower; INFEASIBLE proves the board optimal for
              its body (EXACT).  On a timeout k climbs from --k0: lb = 1 + the largest k refuted.
  --parts N   N vertical strips, each alone with any free piece, the junctions between strips
              dropped: a fast, weaker bound.
  --target T  one question, "a board of T edges?": FOUND / BELOW (a proof) / OPEN.
  --target T --split   the region cut into a left and a right half.  Each half is bounded
              alone (lbL, lbR), then one joint question per split of the B = 480 - T - body
              breaks allowed: left <= a, right and seam <= B - a, for a = lbL .. B - lbR.
              The splits cover every fill: FOUND is a real board, BELOW (all refuted) a
              proof.

Output rows: id, score, body_breaks, cells, region_breaks, lb, status, ceiling, seconds
(region_breaks is -1 on a partial).  Needs ortools.  Measured: see REPORT.md.
"""
import argparse
import collections
import re
import sys
import time
from pathlib import Path

from ortools.sat.python import cp_model

ROOT = Path(__file__).resolve().parents[2]
NB = ((1, 0), (0, 1), (-1, 0), (0, -1))      # side d = top, right, bottom, left -> (dr, dc)


def read_seed(path):
    return [tuple(int(v) for v in l.split()[-4:]) for l in open(path) if len(l.split()) >= 4]


def neighbours(c):
    r, k = divmod(c, 16)
    return [(r + dr) * 16 + k + dk for dr, dk in NB if 0 <= r + dr < 16 and 0 <= k + dk < 16]


def broken(seed, at):
    """Junctions (c, c2) between two placed cells whose colours differ."""
    out = []
    for c, (p, s) in at.items():
        r, k = divmod(c, 16)
        for d in (0, 1):
            rr, kk = r + NB[d][0], k + NB[d][1]
            c2 = rr * 16 + kk
            if rr < 16 and kk < 16 and c2 in at:
                q, t = at[c2]
                if seed[p][(d + s) % 4] != seed[q][(d + 2 + t) % 4]:
                    out.append((c, c2))
    return out


def parse_box(spec):
    m = re.fullmatch(r"box:(\d+)(?:-(\d+))?,(\d+)(?:-(\d+))?", spec)
    if not m:
        return None
    r0, r1, c0, c1 = (int(v) if v else None for v in m.groups())
    r1, c1 = r0 if r1 is None else r1, c0 if c1 is None else c1
    if not (0 <= r0 <= r1 <= 15 and 0 <= c0 <= c1 <= 15):
        return None
    return {r * 16 + c for r in range(r0, r1 + 1) for c in range(c0, c1 + 1)}


def read_mask(path):
    vals = []
    for line in open(path):
        if not line.strip().startswith("#"):
            vals.extend(line.replace(",", " ").split())
    return {i for i, v in enumerate(vals) if int(v) == 1}


def clue_cells(pos, rot):
    """Cells holding their clue piece in its clue spin (tools/E555_viewer.py's table)."""
    sys.path.insert(0, str(ROOT / "tools"))
    import E555_viewer as V
    orient, _ = V.clue_orient(pos, rot)
    if orient is None:
        return set()
    return {c for c, p, s in V.clue_list(orient) if pos[p] == c and rot[p] == s}


class Region:
    """Legal placements of the free pieces on cells, and the junctions those cells touch.
    A junction belongs to part 0 when every region cell it touches is in `left`, else to 1."""

    def __init__(self, seed, body, cells, pool, left=()):
        col = lambda p, s, d: seed[p][(d + s) % 4]
        kind = lambda p: sum(1 for x in seed[p] if x == 0)
        self.cells, self.place, self.junc = cells, [], []
        cs, left = set(cells), set(left)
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
                        part = 0 if c in left and c2 in left else 1
                        self.junc.append((c, d, c2, (d + 2) % 4, None, part))
                elif c2 in body:
                    part = 0 if c in left else 1
                    self.junc.append((c, d, None, None, col(body[c2][0], body[c2][1], (d + 2) % 4), part))

    def ask(self, k, exact_pool, time_limit, workers, hint=None, limits=None):
        """'At most k breaks?' (limits=(a, b): part 0 <= a and part 1 <= b instead)
        -> (status, {cell: (piece, sides)} or None)."""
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
        matched, count = ([], []), [0, 0]
        for c, d, c2, d2, fixed, part in self.junc:
            count[part] += 1
            if c2 is None:
                if (c, d, fixed) in L:
                    matched[part].append(L[c, d, fixed])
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
                matched[part].append(mj)
        if limits:
            for j in (0, 1):
                m.Add(sum(matched[j]) >= count[j] - limits[j])
        else:
            m.Add(sum(matched[0]) + sum(matched[1]) >= len(self.junc) - k)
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


def strips(region, n):
    """The region's columns cut into n vertical strips, as cell lists."""
    cols = sorted({c % 16 for c in region})
    return [[c for c in region if c % 16 in set(cols[j * len(cols) // n:(j + 1) * len(cols) // n])]
            for j in range(n)]


def write_fill(seed, path, ident, score, body, fill):
    full = dict(body)
    for c, (p, o) in fill.items():
        full[c] = (p, next(s for s in range(4) if tuple(seed[p][(d + s) % 4] for d in range(4)) == o))
    pos, rot = [999] * 256, [0] * 256
    for c, (p, s) in full.items():
        pos[p], rot[p] = c, s
    with open(path, "a") as bf:
        bf.write(",".join([f"{ident}_cb{score}", str(score)] + [str(v) for v in pos + rot]) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--region", default="box:11-15,3-12", help="box:R0-R1,C0-C1 or auto")
    ap.add_argument("--halo", type=int, default=1, help="with --region auto: rings of neighbours")
    ap.add_argument("--holes", help="a 16x16 0/1 mask file instead of --region")
    ap.add_argument("--parts", type=int, default=1, help="vertical strips solved alone (fast bound)")
    ap.add_argument("--target", type=int, default=0, help="ask only for a board of this many edges")
    ap.add_argument("--split", action="store_true", help="with --target: left/right budget splits")
    ap.add_argument("--k0", type=int, default=0, help="first k of the climb")
    ap.add_argument("--kmax", type=int, default=30)
    ap.add_argument("--time", type=float, default=60, help="seconds per CP-SAT call")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--boards", help="append the boards FOUND here")
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--num", type=int, default=0)
    ap.add_argument("--seed_file", default=str(ROOT / "data" / "seed_Edge5.txt"))
    a = ap.parse_args()
    if a.holes:
        fixed_region = read_mask(a.holes)
    elif a.region == "auto":
        fixed_region = None
    else:
        fixed_region = parse_box(a.region)
        if fixed_region is None:
            ap.error(f"--region {a.region}: use auto or box:R0-R1,C0-C1 (rows, columns 0..15, low-high)")
    if a.split and not a.target:
        ap.error("--split needs --target")
    seed = read_seed(a.seed_file)
    rows = [l for l in open(a.inp) if l.strip() and l[0] not in "#%"]
    rows = rows[a.start:a.start + a.num if a.num else None]
    out = open(a.out, "a")
    for i, line in enumerate(rows):
        t0 = time.time()
        f = [x.strip() for x in line.split(",")]
        v = [int(x) for x in f[-512:]]
        pos, rot = v[:256], v[256:]
        full = {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
        empty = set(range(256)) - set(full)
        keep = clue_cells(pos, rot)
        if fixed_region is None:                      # auto: breaks, empty cells, halo
            region = {c for j in broken(seed, full) for c in j} - keep
            front = region | empty
            for _ in range(a.halo):
                front = {n for c in front for n in neighbours(c)} - region - empty - keep
                region |= front
        else:
            region = fixed_region - keep
        region = sorted(region | empty)
        rset = set(region)
        body = {c: ps for c, ps in full.items() if c not in rset}
        used = {p for p, _ in body.values()}
        pool = [p for p in range(256) if p not in used]
        bb = len(broken(seed, body))
        rb = len(broken(seed, full)) - bb if not empty else -1
        score = 480 - bb - rb if rb >= 0 else int(f[1])
        hint = {c: (p, tuple(seed[p][(d + s) % 4] for d in range(4))) for c, (p, s) in full.items() if c in rset}
        R = Region(seed, body, region, pool) if not a.split else None
        if not region:
            lb, status = 0, "EXACT"
        elif a.parts > 1 and not a.target:
            lb, sts = 0, []
            for cells in strips(region, a.parts):
                k, st = Region(seed, body, cells, pool).climb(0, a.kmax, False, a.time, a.workers)
                lb += k
                sts.append(st)
            status = "LB" if lb < rb or "LB" in sts else "EXACT"
        elif a.target and a.split:
            B = 480 - a.target - bb
            left, right = strips(region, 2)
            lbs = [Region(seed, body, h, pool).climb(0, a.kmax, False, a.time, a.workers)[0]
                   for h in (left, right)]
            lb, status = sum(lbs), "BELOW"
            print(f"    halves alone: left >= {lbs[0]}, right >= {lbs[1]}, budget {B}", flush=True)
            R = Region(seed, body, region, pool, left)
            for ta in range(lbs[0], B - lbs[1] + 1):
                t1 = time.time()
                st, fill = R.ask(0, True, a.time, a.workers, hint, (ta, B - ta))
                print(f"    left <= {ta}, right <= {B - ta}: {st} {time.time() - t1:.1f}s", flush=True)
                if st == "FOUND":
                    status = "FOUND"
                    if a.boards:
                        write_fill(seed, a.boards, f[0], a.target, body, fill)
                    break
                if st != "INFEASIBLE":
                    status = "OPEN"
            if status == "BELOW":
                lb = B + 1
        elif a.target:
            B = 480 - a.target - bb
            st, fill = R.ask(B, True, a.time, a.workers, hint)
            status = {"FOUND": "FOUND", "INFEASIBLE": "BELOW"}.get(st, "OPEN")
            lb = B + 1 if status == "BELOW" else 0
            if fill and a.boards:
                write_fill(seed, a.boards, f[0], a.target, body, fill)
        else:
            lb, status, k = None, None, (rb - 1 if rb > 0 else -1)
            while k >= 0:                                 # 1. can the board be beaten?
                st, fill = R.ask(k, True, a.time, a.workers, hint)
                print(f"    <= {k} breaks: {st} {time.time() - t0:.1f}s", flush=True)
                if st == "INFEASIBLE":
                    lb, status = k + 1, ("EXACT" if status is None else "FOUND")
                    break
                if st != "FOUND":
                    break
                status = "FOUND"
                if a.boards:
                    write_fill(seed, a.boards, f[0], 480 - bb - k, body, fill)
                hint, k = fill, k - 1
            if lb is None:                                # 2. else a lower bound
                top = (k if status == "FOUND" else rb - 1) if rb > 0 else a.kmax
                lb, st2 = R.climb(a.k0, top, True, a.time, a.workers)
                status = status or ("EXACT" if st2 == "EXACT" or lb >= rb > 0 else "LB")
        ceil = 480 - bb - lb
        dt = time.time() - t0
        print(f"{a.start + i} {f[0]} score {score} body breaks {bb} cells {len(region)} region breaks {rb} "
              f"lb {lb} {status} ceiling<={ceil} {dt:.1f}s", flush=True)
        out.write(f"{f[0]},{score},{bb},{len(region)},{rb},{lb},{status},{ceil},{dt:.1f}\n")
        out.flush()


if __name__ == "__main__":
    main()
