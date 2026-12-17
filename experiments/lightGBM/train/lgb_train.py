#!/usr/bin/env python3
"""
lgb_train.py -- train the node value bundle and the board model from --learn_dir logs.

    python3 train/lgb_train.py runs/r0/learn [runs/r1/learn ...] --out runs/r0/model

WHAT IS LEARNED (see README.md, "What the model learns")

  Every labelled child carries the teacher's exact counts: reach_r, the boards
  its exhaustive search completed at every row r above it, up to the stop row S.
  From those the trainer builds three targets and fits one LightGBM booster each:

    F  "fertility"  reach_S, the stop-row boards above the child.   objective poisson
                    Its raw score is log E[F]: nats, like the hand score's own
                    lookahead terms, which are logs of option counts.
    D  "depth"      how many rows above the child the search got.  objective l2
                    Dense where F is sparse: at rows 6..10 almost every child has
                    F = 0, but they die at very different heights.
    Q  "quality"    mean fast-dive score of the child's sampled     objective l2
                    stop-row boards (alive children only).
    R  "rank"       D again, but learned as a RANKING within each   objective lambdarank
                    pool (one pool = one query group). F, D and Q also spend
                    effort on what differs between pools (the row, the
                    configuration's colours), which the beam never has to
                    decide: it only ever compares siblings of one pool.

  A bundle blends them with the hand score,

      score = c x hand + a x F + b x D + q x Q + r x R

  and the coefficients are chosen on held-out configurations to maximise what
  the beam actually does with a score: keep the best `width` children of each
  pool. The objective is the share of the shortlist's ALIVE children (F > 0)
  the kept set captures plus the share of its depth gain (2^D - 1, dense where
  alive children are rare), both estimated from the stratified sample with its
  inclusion weights. The shortlist (--model_rerank x width by the hand score)
  holds every child a rerank can move; the tail beyond it is not counted.
  The search is a coordinate ascent over each term's coefficient, on terms
  scaled to unit spread within pools.

  The board model is a fourth booster, l2 on the fast-dive score of a stop-row
  board (both the beam's own dived boards and the teacher's).

SPLITS
  By configuration, never by row or child (siblings share their whole board
  below the child row): 70% train, 15% valid (early stopping and the blend),
  15% test (every number in report.md).

OUTPUT (in --out)
  node_F.txt node_D.txt node_Q.txt node_R.txt   LightGBM text models
  bundle.txt                         the node value bundle (--model)
  board.txt  board_bundle.txt        the board model and its bundle (--model_board)
  report.md  metrics.json            what was learned, against the baselines
"""
import argparse
import json
import math
import os
import sys
import time
import zlib

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lgb_data  # noqa: E402

try:
    import lightgbm as lgb
except ImportError:
    raise SystemExit("lgb_train.py needs LightGBM: pip install -r train/requirements.txt")


# -- Feature groups, for the report ---------------------------------------------

def feature_group(name):
    if name in ("row", "orient"):
        return "context"
    if name == "hand":
        return "hand score"
    if name.startswith("la_"):
        return "lookahead"
    if name.startswith("closure") or name == "d2n":
        return "closure + Mahalanobis"
    if name.startswith("S_c") or name.startswith("D_c"):
        return "colour by colour"
    if name.startswith(("S_", "n_S", "D_", "DR_")):
        return "colour summaries"
    if name.startswith("fit_"):
        return "exact fits"
    if name in ("edges_free", "corner_steps", "top_free"):
        return "frame"
    if name.startswith("left_"):
        return "leftover pieces"
    return "other"


# Where the puzzle's physics fixes a direction (more options above can only help),
# --monotone asks the boosters to respect it.
MONO_UP = ("la_ok", "la_log_nA", "la_log1p_fB", "la_log1p_fC", "la_sum", "fit_min", "fit_mean_log1p",
           "fit_next_cell1", "S_min", "corner_steps") + tuple("fit_col%d" % c for c in range(1, 15))
MONO_DOWN = ("n_S_le0", "n_S_le2", "n_S_le4", "fit_n_le1", "fit_n_le3")


def monotone_vector(names):
    return [1 if n in MONO_UP else -1 if n in MONO_DOWN else 0 for n in names]


# -- Splits ---------------------------------------------------------------------

def three_way(groups, salt):
    u = np.unique(groups)
    h = np.array([zlib.crc32(("%s:%d" % (salt, int(g))).encode()) / 2.0 ** 32 for g in u])
    part = {int(g): (2 if v < 0.15 else 1 if v < 0.30 else 0) for g, v in zip(u, h)}
    return np.array([part[int(g)] for g in groups])     # 0 train, 1 valid, 2 test


# -- Targets ----------------------------------------------------------------------

def node_targets(nodes, meta):
    S = meta["stop_row"]
    row = nodes["row"].astype(int)
    reach = np.stack([nodes["reach_%d" % r] for r in range(16)], axis=1)
    F = nodes["found"].astype(np.float64)
    deepest = row.copy()
    for r in range(1, S + 1):
        deepest = np.where((r > row) & (reach[:, r] > 0), r, deepest)
    D = (deepest - row).astype(np.float64)
    dv = lgb_data.dive_matrix(nodes, meta)
    n = (dv >= 0).sum(axis=1)
    Q = np.where(n > 0, np.where(dv >= 0, dv, 0).sum(axis=1) / np.maximum(n, 1), np.nan)
    return F, D, Q


# -- The decision metric ------------------------------------------------------------

def pool_keys(nodes):
    return nodes.group * 64 + nodes["row"].astype(np.int64)


def selection_recall(nodes, score, value, rerank=4.0, rows=None, idx=None):
    """Per row: the share of the shortlist's `value` mass (weighted by the
    sample's inclusion weights) that keeping each pool's best `width` children
    by `score` captures. Only binding pools (kept > width) count. The model may
    only lift children of the shortlist (pos < rerank x width), so that is the
    mass it is judged on: the tail beyond it is the same for every score, and
    its huge sample weights would only add noise. The rest follow in their
    original order, as in the beamer. Returns {row: (captured, total, pools)}
    and per-pool arrays for the bootstrap."""
    if idx is None:
        idx = np.arange(len(nodes))
    if len(idx) == 0:
        return {}, []
    key = pool_keys(nodes)[idx]
    order = np.lexsort((idx, key))
    idx, key = idx[order], key[order]
    bounds = np.flatnonzero(np.diff(key)) + 1
    starts = np.concatenate([[0], bounds]); ends = np.concatenate([bounds, [len(idx)]])
    out = {}
    per_pool = []
    for s, e in zip(starts, ends):
        ii = idx[s:e]
        row = int(nodes["row"][ii[0]])
        if rows is not None and row not in rows:
            continue
        width = float(nodes["width"][ii[0]]); kept = float(nodes["kept"][ii[0]])
        if kept <= width:
            continue
        w = nodes["weight"][ii].astype(np.float64)
        v = value[ii]
        pos = nodes["pos"][ii]
        elig = pos < rerank * width if rerank > 0 else np.ones(len(ii), bool)
        sc = np.where(elig, score[ii], -np.inf)
        o = np.lexsort((pos, -sc))                     # best score first; ties and the rest by position
        cw = np.cumsum(w[o]) - w[o]
        sel = np.zeros(len(ii), bool)
        sel[o[cw < width]] = True
        cap, tot = float((w * v)[sel].sum()), float((w * v)[elig | sel].sum())
        c = out.setdefault(row, [0.0, 0.0, 0])
        c[0] += cap; c[1] += tot; c[2] += 1
        per_pool.append((row, int(nodes.group[ii[0]]), cap, tot))
    return out, per_pool


def bootstrap_diff(pp_a, pp_b, rows, n=1000, seed=1):
    """CI of (recall_b - recall_a) over configurations, per row."""
    rng = np.random.default_rng(seed)
    res = {}
    for r in rows:
        A = [(g, c, t) for (rr, g, c, t) in pp_a if rr == r]
        B = {g: (c, t) for (rr, g, c, t) in pp_b if rr == r}
        if not A:
            continue
        gs = np.array([g for g, _, _ in A])
        ca = np.array([c for _, c, _ in A]); ta = np.array([t for _, _, t in A])
        cb = np.array([B[g][0] for g in gs]); tb = np.array([B[g][1] for g in gs])
        if ta.sum() <= 0:
            continue
        d0 = cb.sum() / tb.sum() - ca.sum() / ta.sum()
        ds = []
        for _ in range(n):
            k = rng.integers(0, len(gs), len(gs))
            if ta[k].sum() <= 0:
                continue
            ds.append(cb[k].sum() / tb[k].sum() - ca[k].sum() / ta[k].sum())
        lo, hi = (np.percentile(ds, 2.5), np.percentile(ds, 97.5)) if ds else (float("nan"),) * 2
        res[r] = (d0, lo, hi, len(gs))
    return res


# -- Baseline: a GLM on the hand score's parts ----------------------------------------

GLM_FEATURES = ("hand", "la_log_nA", "la_log1p_fB", "la_log1p_fC", "closure_conc", "closure_dem", "d2n", "row")


def fit_glm(X, y, l2=1.0, iters=30):
    """Logistic regression by Newton's method (IRLS), standardised inputs: the
    hand score's own parts, re-weighted to predict survival. If the trees cannot
    beat this, the gain is a re-tuning of the lambdas, not new knowledge."""
    mu, sd = X.mean(0), X.std(0) + 1e-9
    Z = np.hstack([np.ones((len(X), 1)), (X - mu) / sd])
    w = np.zeros(Z.shape[1])
    for _ in range(iters):
        p = 1.0 / (1.0 + np.exp(-np.clip(Z @ w, -30, 30)))
        g = Z.T @ (p - y) + l2 * np.r_[0, w[1:]]
        H = (Z * (p * (1 - p))[:, None]).T @ Z + l2 * np.diag(np.r_[0, np.ones(len(w) - 1)])
        step = np.linalg.solve(H + 1e-9 * np.eye(len(w)), g)
        w -= step
        if np.abs(step).max() < 1e-8:
            break
    return lambda Xn: np.hstack([np.ones((len(Xn), 1)), (Xn - mu) / sd]) @ w


# -- Boosters ---------------------------------------------------------------------------

def base_params(args, objective):
    return dict(objective=objective, learning_rate=args.lr, num_leaves=args.leaves,
                min_data_in_leaf=args.min_leaf, feature_fraction=0.8, bagging_fraction=0.8,
                bagging_freq=1, lambda_l2=1.0, max_bin=255, deterministic=True, force_row_wise=True,
                use_missing=False, zero_as_missing=False, seed=args.seed, num_threads=args.threads,
                verbose=-1)


def train_booster(args, names, X, y, part, objective, label, weight=None, mono=False):
    tr, va = part == 0, part == 1
    if tr.sum() < 50 or va.sum() < 20:
        print("[train] %s: too little data (%d train, %d valid): skipped" % (label, tr.sum(), va.sum()))
        return None
    p = base_params(args, objective)
    if mono:
        p["monotone_constraints"] = monotone_vector(names)
        p["monotone_constraints_method"] = "advanced"
    dtr = lgb.Dataset(X[tr], y[tr], weight=None if weight is None else weight[tr],
                      feature_name=list(names), free_raw_data=False)
    dva = lgb.Dataset(X[va], y[va], weight=None if weight is None else weight[va], reference=dtr)
    t0 = time.time()
    b = lgb.train(p, dtr, num_boost_round=args.trees, valid_sets=[dva], valid_names=["valid"],
                  callbacks=[lgb.early_stopping(args.patience, verbose=False)])
    it = b.best_iteration or b.current_iteration()
    print("[train] %s: %s, %d trees (best of %d), valid %s = %.5g, %.1fs"
          % (label, objective, it, b.current_iteration(), list(b.best_score["valid"].keys())[0],
             list(b.best_score["valid"].values())[0], time.time() - t0))
    b.best_iteration = it
    return b


def train_ranker(args, names, X, grade, keys, part, label="R"):
    """LambdaRank: within each pool (query group), order the children by grade.
    LightGBM wants each group's rows contiguous, so rows are sorted by pool."""
    def grouped(mask):
        idx = np.flatnonzero(mask)
        idx = idx[np.argsort(keys[idx], kind="stable")]
        _, sizes = np.unique(keys[idx], return_counts=True)     # np.unique sorts: same order as idx
        return idx, sizes
    tr, gtr = grouped(part == 0)
    va, gva = grouped(part == 1)
    if len(gtr) < 5 or len(gva) < 2:
        print("[train] %s: too few pools (%d train, %d valid): skipped" % (label, len(gtr), len(gva)))
        return None
    p = base_params(args, "lambdarank")
    top = int(grade.max()) + 1
    p.update(metric="ndcg", eval_at=[64], label_gain=[float(2 ** g - 1) for g in range(max(top, 2))],
             lambdarank_truncation_level=int(max(gtr.max(), gva.max())))
    p.pop("bagging_fraction"); p.pop("bagging_freq")          # bagging rows would break up the groups
    dtr = lgb.Dataset(X[tr], grade[tr], group=gtr, feature_name=list(names), free_raw_data=False)
    dva = lgb.Dataset(X[va], grade[va], group=gva, reference=dtr)
    t0 = time.time()
    b = lgb.train(p, dtr, num_boost_round=args.trees, valid_sets=[dva], valid_names=["valid"],
                  callbacks=[lgb.early_stopping(args.patience, verbose=False)])
    it = b.best_iteration or b.current_iteration()
    print("[train] %s: lambdarank over %d pools, %d trees (best of %d), valid ndcg@64 = %.5g, %.1fs"
          % (label, len(gtr), it, b.current_iteration(), list(b.best_score["valid"].values())[0], time.time() - t0))
    b.best_iteration = it
    return b


def pool_spread(score, keys, idx):
    """The mean within-pool standard deviation of a score: the scale on which
    the beam sees it (a constant shift per pool changes no decision)."""
    k = keys[idx]; v = score[idx]
    u, inv = np.unique(k, return_inverse=True)
    n = np.bincount(inv); m = np.bincount(inv, v) / n
    var = np.bincount(inv, (v - m[inv]) ** 2) / n
    sd = float(np.sqrt(var[n > 1]).mean()) if (n > 1).any() else 0.0
    return sd if sd > 0 else 1.0


def raw(b, X):
    return b.predict(X, raw_score=True, num_iteration=b.best_iteration) if b is not None else np.zeros(len(X))


def shap_groups(b, X, names, n=4000, seed=3):
    if b is None or len(X) == 0:
        return {}
    rng = np.random.default_rng(seed)
    k = rng.choice(len(X), min(n, len(X)), replace=False)
    c = b.predict(X[k], pred_contrib=True, num_iteration=b.best_iteration)[:, :-1]
    imp = np.abs(c).mean(0)
    by = {}
    for nm, v in zip(names, imp):
        by[feature_group(nm)] = by.get(feature_group(nm), 0.0) + float(v)
    top = sorted(zip(names, imp), key=lambda t: -t[1])[:12]
    return {"groups": by, "top": [(a, float(v)) for a, v in top]}


# -- Main -----------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dirs", nargs="+", help="--learn_dir directories (any number of runs and rounds)")
    ap.add_argument("--out", required=True, help="directory for the models, bundles and report")
    ap.add_argument("--rows", default=None, help="child rows to train on, A-B (default: all logged)")
    ap.add_argument("--trees", type=int, default=600, help="boosting rounds at most (default 600)")
    ap.add_argument("--leaves", type=int, default=31)
    ap.add_argument("--min_leaf", type=int, default=100)
    ap.add_argument("--lr", type=float, default=0.1,
                    help="learning rate (default 0.1: half the trees of 0.05 at the same recall, so half the cost a child)")
    ap.add_argument("--patience", type=int, default=50, help="early stopping rounds")
    ap.add_argument("--monotone", action="store_true", help="physics-direction monotone constraints")
    ap.add_argument("--rerank", type=float, default=4.0, help="the beamer's --model_rerank (shortlist)")
    ap.add_argument("--row_pools", type=int, default=15,
                    help="validation pools a row needs to get its own blend (default 15)")
    ap.add_argument("--threads", type=int, default=os.cpu_count())
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--salt", default="e555", help="split salt: configurations stay on their side")
    ap.add_argument("--smoke", action="store_true", help="tiny boosters, for check.sh")
    args = ap.parse_args()
    if args.smoke:
        args.trees, args.leaves, args.min_leaf, args.patience = 20, 7, 5, 10
    os.makedirs(args.out, exist_ok=True)
    t_start = time.time()

    nodes, meta = lgb_data.load(args.dirs, "nodes")
    boards, _ = lgb_data.load(args.dirs, "boards")
    names = meta["feature_names"]
    S = meta["stop_row"]
    keep = nodes["censored"] == 0
    if args.rows:
        a, b = (int(v) for v in args.rows.split("-"))
        keep &= (nodes["row"] >= a) & (nodes["row"] <= b)
    nodes = nodes.subset(keep) if not keep.all() else nodes
    if keep.shape[0] and not keep.all():
        nodes.group = (nodes["dir"].astype(np.int64) << 32) | nodes["cfg"].astype(np.int64)
    X = nodes.features(names)
    F, D, Q = node_targets(nodes, meta)
    alive = (F > 0).astype(np.float64)
    split_on = nodes.group
    if len(np.unique(nodes.group)) < 20:
        # Too few configurations for an honest split (check.sh's smoke run has 4):
        # split by pool instead. Siblings then leak across the split, so the
        # numbers mean nothing; the plumbing is all such a run tests.
        print("[data] only %d configurations: splitting by pool, not by configuration (plumbing test only)"
              % len(np.unique(nodes.group)))
        split_on = pool_keys(nodes)
    part = three_way(split_on, args.salt)
    rows = sorted(set(nodes["row"].astype(int).tolist()))
    print("[data] %d children from %d configurations (%d/%d/%d train/valid/test), rows %s, stop row %d"
          % (len(nodes), len(np.unique(nodes.group)), (part == 0).sum(), (part == 1).sum(), (part == 2).sum(),
             rows, S))
    for r in rows:
        k = nodes["row"] == r
        print("[data]   row %2d: %7d children, alive %.2f%%, mean depth %.2f, Q on %d"
              % (r, k.sum(), 100 * alive[k].mean(), D[k].mean(), np.isfinite(Q[k]).sum()))

    # The three node boosters.
    bF = train_booster(args, names, X, F, part, "poisson", "F", mono=args.monotone)
    bD = train_booster(args, names, X, D, part, "regression", "D", mono=args.monotone)
    hasQ = np.isfinite(Q)
    bQ = None
    if hasQ.sum() > 200:
        partQ = np.where(hasQ, part, 3)
        bQ = train_booster(args, names, X, np.nan_to_num(Q), partQ, "regression", "Q")
    bR = train_ranker(args, names, X, np.rint(D).astype(np.float64), pool_keys(nodes), part)

    # Baselines and the blend, on valid (fit) and test (report).
    hand = nodes["hand"].astype(np.float64)
    gX = nodes.features(GLM_FEATURES).astype(np.float64)
    glm = fit_glm(gX[part == 0], alive[part == 0]) if alive[part == 0].sum() > 5 else None
    s_glm = glm(gX) if glm else hand
    rF, rD, rQ, rR = raw(bF, X), raw(bD, X), raw(bQ, X), raw(bR, X)
    va_idx, te_idx = np.flatnonzero(part == 1), np.flatnonzero(part == 2)
    binding_rows = sorted({int(r) for r, k, w in zip(nodes["row"], nodes["kept"], nodes["width"]) if k > w})
    gain = 2.0 ** D - 1.0

    def rec(score, idx, value=alive):
        o, pp = selection_recall(nodes, score, value, args.rerank, idx=idx)
        tot_c = sum(v[0] for v in o.values()); tot_t = sum(v[1] for v in o.values())
        return (tot_c / tot_t if tot_t > 0 else float("nan")), o, pp

    def objective(score, idx):
        a_, _, _ = rec(score, idx)
        g_, _, _ = rec(score, idx, gain)
        return (0.0 if a_ != a_ else a_) + (0.0 if g_ != g_ else g_)

    # Every term on one scale: its mean spread within the validation pools.
    keys = pool_keys(nodes)
    terms = [("hand", hand), ("F", rF), ("D", rD)] + ([("Q", rQ)] if bQ is not None else []) \
        + ([("R", rR)] if bR is not None else [])
    tnames = [nm for nm, _ in terms]
    sd = {nm: pool_spread(v, keys, va_idx) for nm, v in terms}
    Z = {nm: v / sd[nm] for nm, v in terms}
    ladder = (0.0, 0.1, 0.25, 0.5, 1.0, 2.0, 4.0)

    def ascend(idx, starts):
        """Coordinate ascent over the unit-scale weights, from each start."""
        best_w, best_v = None, -1.0
        for w in starts:
            v0 = objective(sum(w[k] * Z[k] for k in tnames), idx)
            for _ in range(3):
                moved = False
                for nm in tnames:
                    for c_ in ladder:
                        if c_ == w[nm]:
                            continue
                        trial = dict(w); trial[nm] = c_
                        if not any(trial.values()):
                            continue
                        v = objective(sum(trial[k] * Z[k] for k in tnames), idx)
                        if v > v0 + 1e-9:
                            w, v0, moved = trial, v, True
                if not moved:
                    break
            if v0 > best_v:
                best_w, best_v = w, v0
        return best_w, best_v

    alone = [{k: (1.0 if k == nm else 0.0) for k in tnames} for nm in tnames]
    glob_w, glob_v = ascend(va_idx, alone)
    print("[blend] all rows: " + " + ".join("%.3g x %s" % (glob_w[nm], nm) for nm in tnames if glob_w[nm])
          + "  (per-pool spread units; valid alive + gain recall %.4f)" % glob_v)
    # Then each binding row on its own, where its validation pools are enough to
    # fit on: it keeps its own blend only if that beats the shared one there by 1%.
    row_w = {}
    va_row = nodes["row"][va_idx].astype(int)
    for rr in binding_rows:
        idx_r = va_idx[va_row == rr]
        n_pools = len(np.unique(keys[idx_r]))
        if n_pools < args.row_pools:
            continue
        v_glob = objective(sum(glob_w[k] * Z[k] for k in tnames), idx_r)
        w_r, v_r = ascend(idx_r, [glob_w] + alone)
        if v_r > 1.01 * v_glob + 1e-9:
            row_w[rr] = w_r
            print("[blend] row %d: " % rr + (" + ".join("%.3g x %s" % (w_r[nm], nm) for nm in tnames if w_r[nm]))
                  + "  (valid %.4f, shared blend %.4f, %d pools)" % (v_r, v_glob, n_pools))
    unit = lambda w: {nm: w[nm] / sd[nm] for nm in tnames}    # back to raw units for the bundle
    coef = unit(glob_w)
    c, a, b, q, r = (coef.get(k, 0.0) for k in ("hand", "F", "D", "Q", "R"))
    row_coef = {rr: unit(w) for rr, w in row_w.items()}
    rowv = nodes["row"].astype(int)
    s_shared = sum(coef[nm] * v for nm, v in terms)
    s_blend = s_shared.copy()
    for rr, cf in row_coef.items():
        k = rowv == rr
        s_blend[k] = sum(cf[nm] * v[k] for nm, v in terms)
    best_w, best_v = glob_w, glob_v
    # The beamer adds sum coef_j x raw_j; constant offsets (Q is in edges, ~450)
    # shift every child of a pool alike and change no decision.

    # Test-set report.
    scores = {"hand": hand, "glm": s_glm, "F": rF, "D": rD, "shared": s_shared, "blend": s_blend}
    if bQ is not None:
        scores["Q"] = rQ
    if bR is not None:
        scores["R"] = rR
    table, pps = {}, {}
    for nm, s in scores.items():
        tot, o, pp = rec(s, te_idx)
        totF, oF, _ = rec(s, te_idx, F)
        totG, oG, _ = rec(s, te_idx, gain)
        table[nm] = {"alive_recall": tot, "F_recall": totF, "gain_recall": totG,
                     "by_row": {int(r): (v[0] / v[1] if v[1] > 0 else float("nan")) for r, v in o.items()},
                     "pools": {int(r): v[2] for r, v in o.items()}}
        pps[nm] = pp
    ci = bootstrap_diff(pps["hand"], pps["blend"], binding_rows)
    ci_glm = bootstrap_diff(pps["glm"], pps["blend"], binding_rows)

    # The board model.
    bB, board_metrics = None, {}
    if len(boards) > 200:
        bnames = names
        BX = boards.features(bnames).copy()
        BX[:, names.index("hand")] = 0.0            # teacher boards have no hand score: no one gets it
        by = boards["score"].astype(np.float64)
        bpart = three_way(boards.group if len(np.unique(boards.group)) >= 20 else np.arange(len(boards)), args.salt)
        bB = train_booster(args, bnames, BX, by, bpart, "regression", "board")
        if bB is not None:
            te = bpart == 2
            pr = raw(bB, BX)
            if te.sum() > 10:
                rk = lambda v: np.argsort(np.argsort(v))
                sp = float(np.corrcoef(rk(pr[te]), rk(by[te]))[0, 1])
                thr = np.percentile(by[te], 90)
                top = pr[te] >= np.percentile(pr[te], 75)
                cap = float((by[te][top] >= thr).sum() / max(1, (by[te] >= thr).sum()))
                board_metrics = {"spearman": sp, "test_boards": int(te.sum()), "p90_score": float(thr),
                                 "top_quarter_captures_p90": cap}
                print("[board] test: Spearman %.3f; the model's top quarter holds %.0f%% of the boards >= p90 (%g)"
                      % (sp, 100 * cap, thr))

    # Export.
    lo, hi = (min(rows), max(rows)) if rows else (1, 1)
    used = []                                   # (term name, file): used by the shared blend or a row's
    for nm, bst, fn in (("F", bF, "node_F.txt"), ("D", bD, "node_D.txt"), ("Q", bQ, "node_Q.txt"),
                        ("R", bR, "node_R.txt")):
        if bst is None:
            continue
        bst.save_model(os.path.join(args.out, fn), num_iteration=bst.best_iteration)
        if coef.get(nm, 0.0) != 0.0 or any(cf.get(nm, 0.0) != 0.0 for cf in row_coef.values()):
            used.append((nm, fn))
    with open(os.path.join(args.out, "bundle.txt"), "w") as f:
        f.write("# node value bundle: lgb_train.py %s\n" % " ".join(sys.argv[1:]))
        f.write("feature_version %d\nfeature_hash %s\nfeature_count %d\n"
                % (meta["feature_version"], meta["feature_hash"], meta["feature_count"]))
        f.write("rows %d %d\nhand_coef %.17g\n" % (lo, hi, c))
        for nm, fn in used:
            f.write("term %.17g %s\n" % (coef.get(nm, 0.0), fn))
        for rr in sorted(row_coef):
            cf = row_coef[rr]
            f.write("row %d %.17g %s\n" % (rr, cf["hand"], " ".join("%.17g" % cf.get(nm, 0.0) for nm, _ in used)))
    if bB is not None:
        bB.save_model(os.path.join(args.out, "board.txt"), num_iteration=bB.best_iteration)
        with open(os.path.join(args.out, "board_bundle.txt"), "w") as f:
            f.write("# board model bundle: lgb_train.py %s\n" % " ".join(sys.argv[1:]))
            f.write("feature_version %d\nfeature_hash %s\nfeature_count %d\n"
                    % (meta["feature_version"], meta["feature_hash"], meta["feature_count"]))
            f.write("rows %d %d\nhand_coef 0\nterm 1 board.txt\n" % (S, S))

    shap = {"F": shap_groups(bF, X[te_idx], names), "D": shap_groups(bD, X[te_idx], names),
            "R": shap_groups(bR, X[te_idx], names)}
    metrics = {"data": {"children": int(len(nodes)), "configs": int(len(np.unique(nodes.group))),
                        "rows": rows, "stop_row": S, "dirs": args.dirs},
               "blend": {"hand": c, "F": a, "D": b, "Q": q, "R": r},
               "blend_unit": {k: float(v) for k, v in best_w.items()}, "blend_objective_valid": best_v,
               "row_blends": {int(rr): {k: float(v) for k, v in w.items()} for rr, w in row_w.items()},
               "test": table, "blend_vs_hand_ci": {int(k): v for k, v in ci.items()},
               "blend_vs_glm_ci": {int(k): v for k, v in ci_glm.items()},
               "trees": {k: (v.best_iteration if v is not None else 0)
                         for k, v in (("F", bF), ("D", bD), ("Q", bQ), ("R", bR), ("board", bB))},
               "board": board_metrics, "shap": shap, "seconds": time.time() - t_start}
    with open(os.path.join(args.out, "metrics.json"), "w") as f:
        json.dump(metrics, f, indent=1, default=float)
    write_report(args, metrics, binding_rows, nodes, alive, D, part)
    print("[done] %s: bundle.txt%s, report.md (%.0fs)" % (args.out, ", board_bundle.txt" if bB else "",
                                                          time.time() - t_start))


def write_report(args, m, binding_rows, nodes, alive, D, part):
    t = m["test"]
    L = []
    L.append("# Round report: %s\n" % args.out)
    L.append("Data: %d labelled children from %d configurations (%s); stop row %d. Test = 15%% of the "
             "configurations, never seen in training or in the blend fit.\n"
             % (m["data"]["children"], m["data"]["configs"], ", ".join(m["data"]["dirs"]), m["data"]["stop_row"]))
    L.append("## Labels by row\n")
    L.append("| row | children | alive (reach the stop row) | mean depth gained |")
    L.append("|---|---|---|---|")
    for r in m["data"]["rows"]:
        k = nodes["row"] == r
        L.append("| %d | %d | %.2f%% | %.2f |" % (r, k.sum(), 100 * alive[k].mean(), D[k].mean()))
    L.append("\n## The decision: keep the best `width` of each binding pool\n")
    L.append("Share of the shortlist's alive children kept (inclusion-weighted; the shortlist is the best "
             "--model_rerank x width by the hand score, the only children a rerank can move), test configurations. "
             "`hand` is the beamer's score, `glm` a logistic re-weighting of its parts, "
             "`F`/`D`/`Q`/`R` one booster alone, `shared` the one blend fitted over all rows, `blend` the "
             "bundle (the shared blend, or a row's own where it earned one). Below the rows: the same over all "
             "binding rows, then the share of the boards found (F recall) and of the depth gain 2^D - 1 "
             "(gain recall) kept.\n")
    names = list(t.keys())
    L.append("| row | pools | " + " | ".join(names) + " |")
    L.append("|---|---|" + "---|" * len(names))
    for r in binding_rows:
        cells = []
        for nm in names:
            v = t[nm]["by_row"].get(r, float("nan"))
            cells.append("%.3f" % v if v == v else "-")
        L.append("| %d | %d | %s |" % (r, t["hand"]["pools"].get(r, 0), " | ".join(cells)))
    L.append("| all | | " + " | ".join("%.3f" % t[nm]["alive_recall"] for nm in names) + " |")
    L.append("| F recall | | " + " | ".join("%.3f" % t[nm]["F_recall"] for nm in names) + " |")
    L.append("| gain recall | | " + " | ".join("%.3f" % t[nm]["gain_recall"] for nm in names) + " |\n")
    L.append("Blend minus hand, 95% bootstrap interval over test configurations:\n")
    for r, (d, lo, hi, n) in sorted(m["blend_vs_hand_ci"].items()):
        L.append("- row %d: %+.3f [%+.3f, %+.3f] over %d pools%s" % (r, d, lo, hi, n, "  **significant**" if lo > 0 else ""))
    L.append("\nBlend minus GLM:\n")
    for r, (d, lo, hi, n) in sorted(m["blend_vs_glm_ci"].items()):
        L.append("- row %d: %+.3f [%+.3f, %+.3f]%s" % (r, d, lo, hi, "  **significant**" if lo > 0 else ""))
    bl = m["blend"]
    L.append("\nBlend: score = %.4g x hand + %.4g x F + %.4g x D + %.4g x Q + %.4g x R in raw units; in units of "
             "each term's spread within a pool: %s (fitted on the validation configurations). Trees: %s.\n"
             % (bl["hand"], bl["F"], bl["D"], bl["Q"], bl["R"],
                ", ".join("%s %g" % kv for kv in m["blend_unit"].items()), m["trees"]))
    for rr, w in sorted(m["row_blends"].items()):
        L.append("- row %d has its own blend: %s\n" % (rr, ", ".join("%s %g" % kv for kv in w.items() if kv[1])))
    if m["board"]:
        b = m["board"]
        L.append("## Board model\n")
        L.append("Test: %d boards; Spearman %.3f between predicted and dived score; the model's top quarter "
                 "holds %.0f%% of the boards at or above the 90th percentile (%g). A random quarter holds 25%%.\n"
                 % (b["test_boards"], b["spearman"], 100 * b["top_quarter_captures_p90"], b["p90_score"]))
    for head in ("F", "D", "R"):
        s = m["shap"].get(head)
        if not s:
            continue
        L.append("## What drives %s (mean |SHAP|, test children)\n" % head)
        tot = sum(s["groups"].values()) or 1.0
        for g, v in sorted(s["groups"].items(), key=lambda kv: -kv[1]):
            L.append("- %s: %.0f%%" % (g, 100 * v / tot))
        L.append("\nTop features: " + ", ".join("%s (%.3f)" % (a, v) for a, v in s["top"]) + "\n")
    with open(os.path.join(args.out, "report.md"), "w") as f:
        f.write("\n".join(L) + "\n")


if __name__ == "__main__":
    main()
