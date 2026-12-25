#!/usr/bin/env python3
"""mitm.py -- meet in the middle: two boards' bottoms that share no piece, one turned on top.

    python3 experiments/christmas_2026/mitm.py boards.csv [more.csv ...] --rows K --out sandwiches.csv

Takes rows 0..K-1 of every board (any canonical E555 CSV), finds the pairs of boards
whose bottoms share no piece, and writes for each pair two "sandwich" partials: A's
rows 0..K-1 at the bottom and B's turned 180 degrees as rows 16-K..15, and the other
way round.  The middle rows K..15-K are open (the centre clue's cells among them).
It prints the overlap histogram and, per sandwich, how many ways the edge pieces left
can chain up the two open side columns (0: the frame must break).
--framed F --max N also writes up to N copies of each closable sandwich with a
perfect side frame placed.  Finish them with the diver, e.g.

    bin/E555_diver data/seed_Edge5.txt sandwiches.csv out.csv --pin_clue 1 --backtrack \
        --end_dive 10000 --end_polish 20000 --emit_score 1

Measured on the cb8s10b6 corpus of 2026-12-18 and 12-21 (29,280 boards): rows 0..1 75,045 disjoint pairs,
rows 0..3 11 (64 pieces each), rows 0..4 at best 2 shared pieces, rows 0..5 8,
rows 0..6 17.  The best K = 4 sandwich dived to 455 (frankenstein_455.csv).  Standard library only.
"""
import argparse
import random
from pathlib import Path

SEED = Path(__file__).resolve().parents[2] / "data" / "seed_Edge5.txt"


def read_seed(path):
    return [tuple(int(v) for v in l.split()) for l in open(path) if len(l.split()) == 4]


def arcs(seed):
    arc = {}
    for p, t in enumerate(seed):
        g = [d for d in range(4) if t[d] == 0]
        if len(g) == 1:
            arc[p] = (t[(g[0] - 1) % 4], t[(g[0] + 1) % 4])
    return arc


def chains(arc, start, end, edges, n):
    out = []

    def rec(i, cur, seq):
        if i == n:
            if cur == end:
                out.append(list(seq))
            return
        for p in edges:
            if p not in seq and arc[p][0] == cur:
                seq.append(p)
                rec(i + 1, arc[p][1], seq)
                seq.pop()
    rec(0, start, [])
    return out


def spin_for(seed, p, r, c):
    for s in range(4):
        o = [seed[p][(d + s) % 4] for d in range(4)]
        if ((o[0] == 0) == (r == 15) and (o[1] == 0) == (c == 15)
                and (o[2] == 0) == (r == 0) and (o[3] == 0) == (c == 0)):
            return s


def popcount(x):
    return bin(x).count("1")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("inputs", nargs="+")
    ap.add_argument("--rows", type=int, default=4)
    ap.add_argument("--out", required=True)
    ap.add_argument("--framed")
    ap.add_argument("--max", type=int, default=3)
    ap.add_argument("--seed_file", default=str(SEED))
    a = ap.parse_args()
    K = a.rows
    seed = read_seed(a.seed_file)
    arc = arcs(seed)
    boards = []                                  # (id, cell->(piece, spin))
    for fn in a.inputs:
        for line in open(fn):
            if not line.strip() or line[0] in "#%":
                continue
            f = [v.strip() for v in line.split(",")]
            v = [int(x) for x in f[-512:]]
            at = {v[p]: (p, v[256 + p]) for p in range(256) if v[p] != 999}
            if all(c in at for c in range(16 * K)):
                boards.append((f[0], at))
    bottoms = {}                                  # piece mask -> first board index
    for i, (_, at) in enumerate(boards):
        m = 0
        for c in range(16 * K):
            m |= 1 << at[c][0]
        bottoms.setdefault(m, i)
    keys = list(bottoms)
    hist = {}
    pairs = []
    for x in range(len(keys)):
        kx = keys[x]
        for y in range(x + 1, len(keys)):
            o = popcount(kx & keys[y])
            if o < 8:
                hist[o] = hist.get(o, 0) + 1
            if o == 0:
                pairs.append((bottoms[kx], bottoms[keys[y]]))
    print(f"rows 0..{K - 1}: {len(boards)} boards, {len(keys)} distinct bottoms; "
          f"pairs by shared pieces (0..7): {dict(sorted(hist.items()))}")
    out = open(a.out, "w")
    framed = open(a.framed, "w") if a.framed else None
    rnd = random.Random(1)
    n = 16 - 2 * K
    for i, j in pairs:
        for A, B in ((i, j), (j, i)):
            cell = {}
            for c in range(16 * K):
                r, k = divmod(c, 16)
                cell[c] = boards[A][1][c]
                p, s = boards[B][1][c]
                cell[(15 - r) * 16 + 15 - k] = (p, (s + 2) % 4)
            pos, rot = [999] * 256, [0] * 256
            for c, (p, s) in cell.items():
                pos[p], rot[p] = c, s
            col = lambda r, k, d: seed[cell[r * 16 + k][0]][(d + cell[r * 16 + k][1]) % 4]
            edges = [p for p in range(256) if pos[p] == 999 and p in arc]
            Lc = chains(arc, col(K - 1, 0, 0), col(16 - K, 0, 2), edges, n)       # up the left
            Rc = {}
            for s in chains(arc, col(16 - K, 15, 2), col(K - 1, 15, 0), edges, n):  # down the right
                Rc.setdefault(frozenset(s), []).append(s)
            combos = [(l, r) for l in Lc for r in Rc.get(frozenset(edges) - frozenset(l), [])]
            name = f"mitm{K}_{boards[A][0]}__{boards[B][0]}"
            print(f"{name}: side-frame closures {len(combos)}")
            out.write(",".join([name, "0"] + [str(v) for v in pos + rot]) + "\n")
            if framed:
                rnd.shuffle(combos)
                for t, (l, r) in enumerate(combos[:a.max]):
                    P, R = list(pos), list(rot)
                    for q, p in enumerate(l):
                        P[p], R[p] = (K + q) * 16, spin_for(seed, p, K + q, 0)
                    for q, p in enumerate(r):
                        P[p], R[p] = (15 - K - q) * 16 + 15, spin_for(seed, p, 15 - K - q, 15)
                    framed.write(",".join([f"{name}_fr{t}", "0"] + [str(v) for v in P + R]) + "\n")


if __name__ == "__main__":
    main()
