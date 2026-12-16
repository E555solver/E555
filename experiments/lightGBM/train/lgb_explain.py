#!/usr/bin/env python3
"""
lgb_explain.py -- look inside a trained model, in plain words.

A gradient-boosted model is a SUM of small decision trees. Each tree asks a few
yes/no questions about the board ("are fewer than 2 pieces left that fit above
column 7?") and answers with a number, a leaf value. The model's raw score is
the sum of the leaves the board lands in, one per tree. Nothing else is hidden
in it, so it can be read: this script prints

  --tree K          tree K as nested questions, with how many training children
                    reached each leaf and what the leaf adds to the score
  --importance      which features the trees split on most (total gain)
  --child           one labelled child from a --learn_dir: what the teacher found
                    above it, its key features, its path through tree 0, and its
                    SHAP values -- how much each feature pushed THIS score up or
                    down from the average (they add up exactly to the raw score)

    python3 train/lgb_explain.py runs/r0/model/node_F.txt --tree 0
    python3 train/lgb_explain.py runs/r0/model/node_F.txt --importance
    python3 train/lgb_explain.py runs/r0/model/node_F.txt --child runs/r0/learn --row 6 --pick alive
    python3 train/lgb_explain.py runs/r0/model/board.txt --child runs/r0/learn --boards --pick best

A Poisson model (node_F) scores in nats: its raw score is log E[stop-row boards
above the child], so +0.69 doubles the expected count and -2.3 divides it by ten.
"""
import argparse
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lgb_data  # noqa: E402

try:
    import lightgbm as lgb
except ImportError:
    raise SystemExit("lgb_explain.py needs LightGBM: pip install -r train/requirements.txt")


def walk(node, names, depth, out, max_depth):
    pad = "    " * depth
    if "leaf_value" in node:
        out.append("%s-> leaf: %+.4f   (%d training children)" % (pad, node["leaf_value"], node.get("leaf_count", 0)))
        return
    f = names[node["split_feature"]]
    thr = node["threshold"]
    if depth >= max_depth:
        out.append("%s... (deeper questions on %s and others)" % (pad, f))
        return
    out.append("%sif %s <= %.6g:   (%d children)" % (pad, f, thr, node.get("internal_count", 0)))
    walk(node["left_child"], names, depth + 1, out, max_depth)
    out.append("%selse (%s > %.6g):" % (pad, f, thr))
    walk(node["right_child"], names, depth + 1, out, max_depth)


def path(node, names, x, out):
    """The questions one feature vector answers on its way through a tree."""
    while "leaf_value" not in node:
        f = node["split_feature"]
        go_left = float(x[f]) <= node["threshold"]
        out.append("  %s = %.6g %s %.6g -> %s" % (names[f], x[f], "<=" if go_left else ">", node["threshold"],
                                                  "yes" if go_left else "no"))
        node = node["left_child"] if go_left else node["right_child"]
    out.append("  leaf: %+.4f" % node["leaf_value"])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("model", help="a LightGBM text model (node_F.txt, node_D.txt, node_Q.txt, board.txt)")
    ap.add_argument("--tree", type=int, default=None, help="print tree K")
    ap.add_argument("--depth", type=int, default=6, help="print trees to this depth (default 6)")
    ap.add_argument("--importance", action="store_true", help="features by total split gain")
    ap.add_argument("--child", metavar="LEARN_DIR", help="explain one labelled record of this --learn_dir")
    ap.add_argument("--boards", action="store_true", help="with --child: a stop-row board record, not a child")
    ap.add_argument("--row", type=int, default=None, help="with --child: only children of this row")
    ap.add_argument("--pick", default="best", choices=("best", "worst", "alive", "dead", "random"),
                    help="which record: highest/lowest model score, an alive/dead one, or random (default best)")
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()

    b = lgb.Booster(model_file=args.model)
    names = b.feature_name()
    dump = b.dump_model()
    trees = dump["tree_info"]
    print("%s: %s, %d trees, %d features" % (args.model, dump.get("objective", "?"), len(trees), len(names)))

    if args.importance:
        gain = b.feature_importance("gain")
        split = b.feature_importance("split")
        tot = gain.sum() or 1.0
        print("\nfeature                      gain%   splits")
        for i in np.argsort(-gain)[:30]:
            if gain[i] <= 0:
                break
            print("  %-26s %5.1f%%  %6d" % (names[i], 100 * gain[i] / tot, split[i]))

    if args.tree is not None:
        t = trees[args.tree]
        out = []
        walk(t["tree_structure"], names, 0, out, args.depth)
        print("\ntree %d (%d leaves; the model adds one leaf of every tree):" % (args.tree, t["num_leaves"]))
        print("\n".join(out))

    if args.child:
        kind = "boards" if args.boards else "nodes"
        log, meta = lgb_data.load([args.child], kind)
        if meta["feature_names"] != names:
            raise SystemExit("the model's features differ from %s's (feature hash %s)" % (args.child, meta["feature_hash"]))
        keep = np.ones(len(log), bool)
        if args.row is not None and not args.boards:
            keep &= log["row"] == args.row
        if not args.boards and "censored" in log.col:
            keep &= log["censored"] == 0
        idx = np.flatnonzero(keep)
        if len(idx) == 0:
            raise SystemExit("no matching records")
        X = log.features(names).copy()
        if args.boards:
            X[:, names.index("hand")] = 0.0         # as the trainer and the beamer feed the board model
        s = b.predict(X[idx], raw_score=True)
        if args.pick == "best":
            i = idx[int(np.argmax(s))]
        elif args.pick == "worst":
            i = idx[int(np.argmin(s))]
        else:
            if args.pick in ("alive", "dead") and not args.boards:
                a = log["found"][idx] > 0
                idx = idx[a] if args.pick == "alive" else idx[~a]
                if len(idx) == 0:
                    raise SystemExit("no %s record" % args.pick)
            i = int(np.random.default_rng(args.seed).choice(idx))
        x = X[i]
        print("\nrecord %d of %s (%s):" % (i, args.child, kind))
        if args.boards:
            print("  stop-row board, %s, fast-dive score %d"
                  % ("from the beam" if log["source"][i] == 0 else "found by the teacher", int(log["score"][i])))
        else:
            S = meta["stop_row"]
            row = int(log["row"][i])
            reach = ", ".join("r%d:%d" % (r, int(log["reach_%d" % r][i])) for r in range(row + 1, S + 1))
            dv = [int(log["dive_%d" % k][i]) for k in range(meta["learn_dives"])]
            dv = [v for v in dv if v >= 0]
            print("  child at row %d, pool position %d of %d kept (width %d), hand score %.4f"
                  % (row, int(log["pos"][i]), int(log["kept"][i]), int(log["width"][i]), float(log["hand"][i])))
            print("  the teacher's exhaustive search above it: %d nodes, boards per row: %s" % (int(log["nodes"][i]), reach))
            print("  fast dives of its stop-row boards: %s" % (dv if dv else "none (no board reached the stop row)"))
        raw_score = float(b.predict(x[None, :], raw_score=True)[0])
        print("  model raw score %+.5f%s" % (raw_score, "  (E[boards] = %.3g)" % np.exp(raw_score)
                                             if dump.get("objective", "").startswith("poisson") else ""))
        out = []
        path(trees[0]["tree_structure"], names, x, out)
        print("\nits path through tree 0:")
        print("\n".join(out))
        c = b.predict(x[None, :], pred_contrib=True)[0]
        base, contrib = c[-1], c[:-1]
        order = np.argsort(-np.abs(contrib))[:15]
        print("\nSHAP: the average score %+.4f, plus each feature's push for this record:" % base)
        for j in order:
            if contrib[j] == 0:
                break
            print("  %+.4f  %-24s = %.6g" % (contrib[j], names[j], x[j]))
        rest = contrib.sum() - contrib[order].sum()
        print("  %+.4f  (all other features)\n  = %+.4f raw score" % (rest, base + contrib.sum()))


if __name__ == "__main__":
    main()
