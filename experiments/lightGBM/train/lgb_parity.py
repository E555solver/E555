#!/usr/bin/env python3
"""
lgb_parity.py -- does the beamer's C predictor score exactly as LightGBM does?

    python3 train/lgb_parity.py BUNDLE LEARN_DIR [--binary bin/E555_beamer_lightGBM] [--rows 5000]

Takes feature rows from a learn directory's logs (the real distribution the
model will see), writes them to a float32 file, has the beamer print each
term's raw score (--model_selftest), and compares with
Booster.predict(raw_score=True) on the same float32 rows. Passes when every
term agrees to 1e-5 (they normally agree to ~1e-12: the same doubles summed in
the same order).

The C reader must also refuse what it cannot predict exactly; this script does
not test refusals, check.sh does.
"""
import argparse
import os
import subprocess
import sys
import tempfile

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lgb_data  # noqa: E402

import lightgbm as lgb  # noqa: E402

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read_bundle(path):
    terms, out = [], {}
    d = os.path.dirname(os.path.abspath(path))
    for line in open(path):
        line = line.split("#", 1)[0].split()
        if not line:
            continue
        if line[0] == "row":           # per-row coefficients: the selftest sums the defaults
            continue
        if line[0] == "term":
            terms.append((float(line[1]), line[2] if line[2].startswith("/") else os.path.join(d, line[2])))
        else:
            out[line[0]] = line[1:]
    out["terms"] = terms
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bundle")
    ap.add_argument("learn_dir")
    ap.add_argument("--binary", default=os.path.join(HERE, "bin", "E555_beamer_lightGBM"))
    ap.add_argument("--rows", type=int, default=5000)
    ap.add_argument("--kind", default="nodes", choices=("nodes", "boards"))
    ap.add_argument("--tol", type=float, default=1e-5)
    args = ap.parse_args()

    log, meta = lgb_data.load([args.learn_dir], args.kind)
    X = log.features(meta["feature_names"]).astype(np.float32)
    if len(X) > args.rows:
        X = X[np.random.default_rng(5).choice(len(X), args.rows, replace=False)]
    X = np.ascontiguousarray(X)
    b = read_bundle(args.bundle)
    seed = os.path.join(HERE, "..", "..", "data", "seed_Edge5.txt")
    with tempfile.TemporaryDirectory() as td:
        xf = os.path.join(td, "x.f32")
        X.tofile(xf)
        flag = "--model" if args.kind == "nodes" else "--model_board"
        r = subprocess.run([args.binary, seed, "--random_edges", flag, args.bundle, "--model_selftest", xf],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit("the beamer failed:\n" + r.stderr)
    C = np.array([[float(v) for v in line.split()] for line in r.stdout.splitlines() if line.strip()])
    if C.shape[0] != len(X):
        raise SystemExit("the beamer printed %d rows for %d" % (C.shape[0], len(X)))
    worst = 0.0
    total = np.zeros(len(X))
    for j, (coef, path) in enumerate(b["terms"]):
        bst = lgb.Booster(model_file=path)
        P = bst.predict(X, raw_score=True)
        d = np.abs(P - C[:, j]).max()
        worst = max(worst, d)
        total += coef * P
        print("term %d %-40s %d trees: max |C - Python| = %.3g" % (j, os.path.basename(path), bst.num_trees(), d))
    d = np.abs(total - C[:, -1]).max()
    worst = max(worst, d)
    print("bundle model part: max |C - Python| = %.3g over %d rows" % (d, len(X)))
    if worst > args.tol:
        raise SystemExit("PARITY FAILED: %.3g > %g" % (worst, args.tol))
    print("parity OK (tolerance %g)" % args.tol)


if __name__ == "__main__":
    main()
