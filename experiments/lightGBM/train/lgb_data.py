#!/usr/bin/env python3
"""
lgb_data.py -- read the beamer's --learn_dir logs.

A learn directory holds, side by side:

    meta.json     what the columns are: node_columns, board_columns, feature_names,
                  the feature hash, the stop row, the dive settings, the command
    nodes.f32     one float32 record per labelled child (len(node_columns) floats)
    boards.f32    one float32 record per dived stop-row board
    rows.csv      one line per (configuration, labelled row): pool size, width, cost
    configs.tsv   configuration index -> its id string and hash

Everything here is plain numpy: a log is a 2-D float32 array and a dict that
maps a column name to its index. Several directories (several runs, several
DAgger rounds) are read into one table; each record gets a `group` id, unique
over all of them, naming its configuration. Train/validation splits are made
BY GROUP: two children of one configuration share their whole board below the
child row, so splitting them would leak the answer from training into
validation and flatter every metric.

Run it directly for a quick look at a directory:

    python3 train/lgb_data.py runs/round0/learn
"""
import json
import os
import sys
import zlib

import numpy as np


def feature_hash(names, version):
    """The hash lgbm_hooks.c computes (FNV-1a 64 over 'v<version>' and the names,
    newline-separated). A model is only ever fed columns with this exact hash."""
    h = 14695981039346656037
    text = ("v%d" % version) + "".join("\n" + n for n in names)
    for b in text.encode():
        h ^= b
        h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return "%016x" % h


class Log:
    """One table: `x` (n x columns float32) and `col` (name -> index)."""

    def __init__(self, x, columns):
        self.x = x
        self.columns = list(columns)
        self.col = {c: i for i, c in enumerate(self.columns)}

    def __len__(self):
        return self.x.shape[0]

    def __getitem__(self, name):
        return self.x[:, self.col[name]]

    def features(self, names):
        return self.x[:, [self.col["f:" + n] for n in names]]

    def subset(self, mask):
        return Log(self.x[mask], self.columns)


def read_meta(d):
    with open(os.path.join(d, "meta.json")) as f:
        meta = json.load(f)
    want = feature_hash(meta["feature_names"], meta["feature_version"])
    if want != meta["feature_hash"]:
        raise SystemExit("%s: meta.json's feature hash %s does not match its names (%s)"
                         % (d, meta["feature_hash"], want))
    return meta


def _read_f32(path, ncol):
    if not os.path.exists(path):
        return np.zeros((0, ncol), np.float32)
    a = np.fromfile(path, dtype=np.float32)
    n = a.size // ncol
    if n * ncol != a.size:            # a run killed mid-record: drop the torn tail
        a = a[: n * ncol]
    return a.reshape(n, ncol)


def load(dirs, kind="nodes"):
    """Read nodes.f32 (kind='nodes') or boards.f32 (kind='boards') of every
    directory into one Log, with three extra columns: 'group' (configuration,
    unique over all directories), 'dir' (directory index) and, for boards,
    nothing else. Returns (log, meta of the first directory)."""
    if isinstance(dirs, str):
        dirs = [dirs]
    metas = [read_meta(d) for d in dirs]
    m0 = metas[0]
    for d, m in zip(dirs, metas):
        if m["feature_hash"] != m0["feature_hash"]:
            raise SystemExit("%s: feature hash %s differs from %s's %s: logs of different "
                             "feature tables cannot be pooled" % (d, m["feature_hash"], dirs[0], m0["feature_hash"]))
        if m["stop_row"] != m0["stop_row"]:
            raise SystemExit("%s: stop row %d differs from %s's %d: labels of different stop rows "
                             "mean different things and cannot be pooled" % (d, m["stop_row"], dirs[0], m0["stop_row"]))
    key = "node_columns" if kind == "nodes" else "board_columns"
    parts, cols = [], None
    for di, (d, m) in enumerate(zip(dirs, metas)):
        c = m[key]
        # Different --learn_dives give different dive columns: _align maps every
        # directory onto the first one's columns (missing dives read as -1).
        a = _read_f32(os.path.join(d, kind + ".f32"), len(c))
        if cols is None:
            cols = c
        if c != cols:
            a = _align(a, c, cols)
        g = np.full((a.shape[0], 1), di, np.float32)
        parts.append(np.hstack([a, g]))
    x = np.vstack(parts) if parts else np.zeros((0, len(cols) + 1), np.float32)
    log = Log(x, list(cols) + ["dir"])
    # One id per configuration over all directories (float64 math, then int64).
    grp = (log["dir"].astype(np.int64) << 32) | log["cfg"].astype(np.int64)
    log.group = grp
    return log, m0


def _align(a, have, want):
    """Re-order the columns of a (named `have`) to `want`; missing ones are -1."""
    out = np.full((a.shape[0], len(want)), -1.0, np.float32)
    idx = {c: i for i, c in enumerate(have)}
    for j, c in enumerate(want):
        if c in idx:
            out[:, j] = a[:, idx[c]]
    return out


def split_groups(groups, valid_share=0.2, salt="e555"):
    """A deterministic split by configuration: a group is in validation when a
    hash of its id falls in the first valid_share of the range. Stable across
    rounds and runs: a configuration never moves between the two sides."""
    u = np.unique(groups)
    h = np.array([zlib.crc32(("%s:%d" % (salt, int(g))).encode()) / 2.0 ** 32 for g in u])
    valid = set(u[h < valid_share].tolist())
    return np.array([int(g) in valid for g in groups])


def dive_matrix(nodes, meta):
    m = meta["learn_dives"]
    return np.stack([nodes["dive_%d" % b] for b in range(m)], axis=1) if m else np.zeros((len(nodes), 0))


def summary(dirs):
    nodes, meta = load(dirs, "nodes")
    boards, _ = load(dirs, "boards")
    S = meta["stop_row"]
    print("%s: %d node records, %d board records, stop row %d, %d features (hash %s)"
          % (", ".join(dirs), len(nodes), len(boards), S, meta["feature_count"], meta["feature_hash"]))
    if not len(nodes):
        return
    print("configurations: %d   censored: %d" % (len(np.unique(nodes.group)), int(nodes["censored"].sum())))
    print("%4s %7s %9s %10s %10s %8s %8s" % ("row", "records", "reach_S", "mean_F", "max_F", "dived", "mean_q"))
    dv = dive_matrix(nodes, meta)
    for r in sorted(set(nodes["row"].astype(int).tolist())):
        k = nodes["row"] == r
        F = nodes["found"][k]
        d = dv[k]
        q = d[d >= 0]
        print("%4d %7d %8.1f%% %10.1f %10.0f %8d %8.1f"
              % (r, k.sum(), 100.0 * (F > 0).mean(), F.mean(), F.max(), (d >= 0).sum(), q.mean() if q.size else float("nan")))
    if len(boards):
        for s, name in ((0, "beam"), (1, "teacher")):
            k = boards["source"] == s
            if k.any():
                sc = boards["score"][k]
                print("boards from the %s: %d, dive score mean %.1f, p90 %.0f, best %.0f"
                      % (name, k.sum(), sc.mean(), np.percentile(sc, 90), sc.max()))


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    summary(sys.argv[1:])
