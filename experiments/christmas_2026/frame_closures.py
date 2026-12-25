#!/usr/bin/env python3
"""frame_closures.py -- can the leftover frame pieces close the two open top corners?

    python3 experiments/christmas_2026/frame_closures.py partials.csv [--out F] [--frames F --max N]

For centre-block partials (rows 0..10 complete, the centre block up to row 15, the
two 5x4 top corners open: rows 11..15 x cols 0..3 and 12..15), the 2 leftover corners
and 14 leftover edges must form two frame chains: up the left column from (10,0)
to the corner and along the top to (15,4), and from (15,11) along the top to the
corner and down to (10,15).  Walking the frame clockwise every edge piece is a fixed
arc between its two frame colours, so each chain is a trail; this counts the
pairs of trails that use the 16 pieces exactly.

Per board it prints: id, leftover edges/corners, perfect closures (0 = every
completion breaks the frame somewhere).  --out writes "id,closures" as CSV.
--frames F writes up to --max N partials per board with one closure placed
(16 more pieces; the 24 inner hole cells stay open), for the diver.

Measured on the Dec 18/21 centre-block corpus (29,280 boards): both corners closable
on 78%; the 1,306 boards with neither corner closable never dived above 462, the
5,094 with one corner never above 463, and every board at 464 or 465 had both.
Standard library only.
"""
import argparse
from pathlib import Path

SEED = Path(__file__).resolve().parents[2] / "data" / "seed_Edge5.txt"


def read_seed(path):
    return [tuple(int(v) for v in l.split()) for l in open(path) if len(l.split()) == 4]


def arcs(seed):
    """Frame colours of every edge/corner piece in clockwise walking order."""
    arc = {}
    for p, t in enumerate(seed):
        g = [d for d in range(4) if t[d] == 0]
        if len(g) == 1:
            arc[p] = (t[(g[0] - 1) % 4], t[(g[0] + 1) % 4])
        elif len(g) == 2:
            a = g[0] if (g[0] + 1) % 4 == g[1] else g[1]
            arc[p] = (t[(a - 1) % 4], t[(a + 2) % 4])
    return arc


def trails(arc, start, end, edges, corners, pattern):
    out = []

    def rec(i, cur, seq):
        if i == len(pattern):
            if cur == end:
                out.append(list(seq))
            return
        for p in (corners if pattern[i] == "c" else edges):
            if p in seq or arc[p][0] != cur:
                continue
            seq.append(p)
            rec(i + 1, arc[p][1], seq)
            seq.pop()
    rec(0, start, [])
    return out


TL = [(11, 0), (12, 0), (13, 0), (14, 0), (15, 0), (15, 1), (15, 2), (15, 3)]
TR = [(15, 12), (15, 13), (15, 14), (15, 15), (14, 15), (13, 15), (12, 15), (11, 15)]


def spin_for(seed, p, r, c):
    for s in range(4):
        o = [seed[p][(d + s) % 4] for d in range(4)]
        if ((o[0] == 0) == (r == 15) and (o[1] == 0) == (c == 15)
                and (o[2] == 0) == (r == 0) and (o[3] == 0) == (c == 0)):
            return s
    raise ValueError(p)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("inp")
    ap.add_argument("--out")
    ap.add_argument("--frames")
    ap.add_argument("--max", type=int, default=0)
    ap.add_argument("--seed_file", default=str(SEED))
    a = ap.parse_args()
    seed = read_seed(a.seed_file)
    arc = arcs(seed)
    nzero = [sum(v == 0 for v in t) for t in seed]
    fo = open(a.frames, "w") if a.frames else None
    co = open(a.out, "w") if a.out else None
    for n, line in enumerate(l for l in open(a.inp) if l.strip() and l[0] not in "#%"):
        f = [v.strip() for v in line.split(",")]
        v = [int(x) for x in f[-512:]]
        pos, rot = v[:256], v[256:]
        at = {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
        if any(r * 16 + c in at for r, c in TL + TR):
            print(f[0], "not a centre-block partial (a frame cell of the open corners is placed)")
            continue
        col = lambda r, c, d: seed[at[r * 16 + c][0]][(d + at[r * 16 + c][1]) % 4]
        left = [p for p in range(256) if pos[p] == 999]
        edges = [p for p in left if nzero[p] == 1]
        corners = [p for p in left if nzero[p] == 2]
        A = trails(arc, col(10, 0, 0), col(15, 4, 3), edges, corners, "eeeeceee")
        B = {}
        for s in trails(arc, col(15, 11, 1), col(10, 15, 0), edges, corners, "eeeceeee"):
            B.setdefault(frozenset(s), []).append(s)
        every = frozenset(edges + corners)
        k = 0
        for s1 in A:
            for s2 in B.get(every - frozenset(s1), []):
                if fo and (not a.max or k < a.max):
                    P, R = list(pos), list(rot)
                    for p, (r, c) in list(zip(s1, TL)) + list(zip(s2, TR)):
                        P[p], R[p] = r * 16 + c, spin_for(seed, p, r, c)
                    fo.write(",".join([f"{f[0]}_F{n}x{k}", "0"] + [str(x) for x in P + R]) + "\n")
                k += 1
        print(f[0], f"edges={len(edges)} corners={len(corners)} closures={k}")
        if co:
            co.write(f"{f[0]},{k}\n")


if __name__ == "__main__":
    main()
