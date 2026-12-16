/*
 * lgbm_model.h -- a small, dependency-free reader and predictor for LightGBM
 * text models (the model.txt that Booster.save_model() writes), and the
 * "bundle" that blends several of them into one score.
 *
 * WHY NOT LINK LIGHTGBM ITSELF?
 *   The C library is large, brings its own thread pool (which fights OpenMP for
 *   the same cores), and allocates on every predict call. A trained gradient-
 *   boosted model, on the other hand, is nothing but a list of binary trees:
 *   each inner node asks "is feature f <= threshold t?" and each leaf holds a
 *   number. The raw score of a row is the SUM of the leaf it reaches in every
 *   tree. Reading that from the text file and walking the trees is ~300 lines,
 *   has no dependency, and is exactly as fast as the real thing for the small
 *   batches a beam row produces.
 *
 * WHAT IS SUPPORTED (and what is refused at load time, never mis-predicted):
 *   - numerical splits, with every missing-value type LightGBM can write
 *     (None, Zero, NaN) and the default-left bit;
 *   - any objective (the raw score is what we use: for poisson it is log(mean),
 *     for regression the mean itself, for binary the log-odds);
 *   - single-output models only (num_class = 1).
 *   Refused: categorical splits, linear trees, multiclass, random-forest mode
 *   (average_output). The trainer (train/lgb_train.py) never produces them.
 *
 * EXACTNESS
 *   Features are passed as float32 (that is how the beamer logs them, and how
 *   Python reads the logs back), and are widened to double before each
 *   comparison, exactly as LightGBM does when it predicts from a float32 numpy
 *   array. Thresholds are read with strtod from the 17-significant-digit text
 *   LightGBM writes, so they are the very doubles the trainer used. Leaf values
 *   are summed in tree order in double. C and Python therefore agree to the
 *   last few ulp; train/lgb_parity.py checks 1e-5.
 *
 * SPEED
 *   All trees live in a few flat arrays (no pointers to chase). predict_batch()
 *   walks the trees TREE-MAJOR over a block of rows: one tree stays hot in L1
 *   while it is applied to up to LGB_BLOCK rows, instead of every row dragging
 *   every tree through the cache. The model is read-only after loading, so any
 *   number of threads may predict at once with their own output buffers.
 */
#ifndef LGBM_MODEL_H
#define LGBM_MODEL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define LGB_BLOCK 64            /* rows per tree-major block */

/* One booster: every tree's nodes and leaves, back to back. Node indices in
   left/right are LOCAL to their tree (as in the text file): >= 0 is an inner
   node, < 0 is the leaf ~v. */
typedef struct {
    int       n_trees;
    int       n_features;       /* max_feature_idx + 1 */
    char      objective[64];    /* first word of the objective= line */
    int32_t  *node_off;         /* tree t's nodes start at node_off[t] */
    int32_t  *leaf_off;         /* ... its leaves at leaf_off[t] */
    int32_t  *feat;             /* per node: split feature */
    double   *thr;              /* per node: threshold */
    uint8_t  *dtype;            /* per node: decision_type bits */
    int32_t  *left, *right;     /* per node: children */
    double   *leaf;             /* per leaf: value */
    int32_t   n_nodes, n_leaves;
} LgbModel;

/* Load a model.txt; returns false with a message in err (never exits). */
bool   lgb_load(LgbModel *m, const char *path, char *err, size_t errlen);
void   lgb_free(LgbModel *m);

/* Raw score of one row (sum of leaves). x holds at least n_features floats. */
double lgb_predict_one(const LgbModel *m, const float *x);

/* Raw scores of n rows, row-major with `stride` floats per row, into out[n].
   Tree-major in blocks of LGB_BLOCK rows. */
void   lgb_predict_batch(const LgbModel *m, const float *x, size_t n, size_t stride,
                         double *out);

/* -- Bundle ---------------------------------------------------------------------
 * A bundle blends boosters into the one number the beam ranks by:
 *
 *     score = hand_coef * hand  +  W * sum_j coef_j * raw_j(x)
 *
 * where hand is the beamer's own score of the child and W is --lambda_model.
 * It is a small text file, one setting per line ('#' starts a comment):
 *
 *     feature_version 1
 *     feature_hash    9f3c0d0e5a1b2c3d
 *     feature_count   93
 *     rows            5 10          (the child rows this bundle was trained for)
 *     hand_coef       0.25
 *     term            1.0  F.model.txt
 *     term            0.6  Q.model.txt
 *     row             6  1.0 0.0 0.0   (optional, after the terms: child row 6 uses
 *                                       hand_coef 1.0 and these term coefficients)
 *
 * A `row` line gives one child row its own coefficients, hand first, then one per
 * term in the order of the term lines: the rows are different problems (at row 5
 * a tenth of the pool survives, at row 8 one child in several thousand), and the
 * trainer fits each its own blend where the data supports it. A row whose term
 * coefficients are all zero ranks by the hand score alone and is not reranked.
 * Model paths are relative to the bundle's own directory. The feature version,
 * hash and count must match the binary's feature table exactly, or the bundle is
 * refused: a model fed the wrong columns does not crash, it silently ranks by
 * noise, which is the worst possible failure. */
#define LGB_MAX_TERMS 8
#define LGB_MAX_ROWS  16
typedef struct {
    int       feature_version;
    uint64_t  feature_hash;
    int       feature_count;
    int       row_lo, row_hi;
    double    hand_coef;
    int       n_terms;
    double    coef[LGB_MAX_TERMS];
    bool      row_set[LGB_MAX_ROWS];                  /* a `row` line overrides this row */
    double    row_hand[LGB_MAX_ROWS];
    double    row_coef[LGB_MAX_ROWS][LGB_MAX_TERMS];
    LgbModel  model[LGB_MAX_TERMS];
    char      path[LGB_MAX_TERMS][512];
    char      file[512];        /* the bundle's own path, for messages */
} LgbBundle;

bool   lgb_bundle_load(LgbBundle *b, const char *path, char *err, size_t errlen);
void   lgb_bundle_free(LgbBundle *b);

/* The coefficients for child row `row` (its `row` line, else the defaults; row
   < 0 = the defaults): returns the term coefficients, sets *hand. */
const double *lgb_bundle_coefs(const LgbBundle *b, int row, double *hand);

/* Does row `row` use any term (false: it ranks by the hand score alone)? */
bool   lgb_bundle_row_active(const LgbBundle *b, int row);

/* The model part of n rows of child row `row`: out[i] = sum_j coef_j * raw_j(x_i),
   without the hand term or W (the caller adds those, it knows the hand scores).
   tmp needs room for n doubles. */
void   lgb_bundle_predict(const LgbBundle *b, int row, const float *x, size_t n, size_t stride,
                          double *out, double *tmp);

#endif /* LGBM_MODEL_H */
