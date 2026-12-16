/*
 * lgbm_model.c -- LightGBM text-model reader, batched predictor, model bundle.
 * See lgbm_model.h for the what and why; this file is the how.
 *
 * THE TEXT FORMAT, as far as prediction needs it
 *
 *     tree
 *     version=v4
 *     num_class=1
 *     max_feature_idx=92
 *     objective=poisson
 *     ...
 *     Tree=0
 *     num_leaves=4
 *     split_feature=12 3 40          one per inner node (num_leaves - 1 of them)
 *     threshold=1.5 0.25 7.0000000000000009
 *     decision_type=2 2 0            bit 0 categorical, bit 1 default-left,
 *                                    bits 2-3 missing type (0 None, 1 Zero, 2 NaN)
 *     left_child=1 -1 -3             >= 0: inner node; < 0: leaf ~v
 *     right_child=2 -2 -4
 *     leaf_value=0.1 -0.3 0.02 0.4   already multiplied by the learning rate
 *     is_linear=0
 *     shrinkage=0.05
 *
 *     Tree=1
 *     ...
 *     end of trees
 *
 * A tree with one leaf has no split lines at all, only leaf_value. With
 * boost_from_average the starting score is folded into the first tree's
 * leaves, so the raw prediction really is just the sum of the leaves.
 */
#include "lgbm_model.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LGB_DT_CATEGORICAL 1u
#define LGB_DT_DEFAULT_LEFT 2u
#define LGB_MISSING(dt) (((dt) >> 2) & 3u)   /* 0 None, 1 Zero, 2 NaN */

/* -- Small helpers ------------------------------------------------------------- */

static void *lgb_grow(void *p, size_t *cap, size_t need, size_t elem) {
    if (need <= *cap) return p;
    size_t c = *cap ? *cap : 1024;
    while (c < need) c *= 2;
    void *q = realloc(p, c * elem);
    if (!q) { fprintf(stderr, "lgbm: out of memory\n"); exit(1); }
    *cap = c;
    return q;
}

static char *lgb_slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    *len = got;
    return buf;
}

/* Does line start with key and '='? Returns the value or NULL. */
static const char *lgb_val(const char *line, const char *key) {
    size_t k = strlen(key);
    return (!strncmp(line, key, k) && line[k] == '=') ? line + k + 1 : NULL;
}

/* Count the space-separated numbers on a value. */
static int lgb_count(const char *v) {
    int n = 0;
    while (*v) {
        while (*v == ' ' || *v == '\t') v++;
        if (!*v) break;
        n++;
        while (*v && *v != ' ' && *v != '\t') v++;
    }
    return n;
}

static bool lgb_ints(const char *v, int32_t *out, int n) {
    for (int i = 0; i < n; i++) {
        char *end;
        long x = strtol(v, &end, 10);
        if (end == v) return false;
        out[i] = (int32_t)x;
        v = end;
    }
    return true;
}

static bool lgb_doubles(const char *v, double *out, int n) {
    for (int i = 0; i < n; i++) {
        char *end;
        errno = 0;
        double x = strtod(v, &end);   /* "inf", "-inf" and "nan" parse too */
        if (end == v) return false;
        out[i] = x;
        v = end;
    }
    return true;
}

/* -- Loading ------------------------------------------------------------------- */

void lgb_free(LgbModel *m) {
    free(m->node_off); free(m->leaf_off);
    free(m->feat); free(m->thr); free(m->dtype);
    free(m->left); free(m->right); free(m->leaf);
    memset(m, 0, sizeof *m);
}

/* One Tree= block's lines, gathered before they are checked and stored. */
typedef struct {
    int num_leaves, num_cat, is_linear;
    const char *split_feature, *threshold, *decision_type, *left_child,
               *right_child, *leaf_value;
} LgbTreeLines;

bool lgb_load(LgbModel *m, const char *path, char *err, size_t errlen) {
    memset(m, 0, sizeof *m);
    size_t len = 0;
    char *buf = lgb_slurp(path, &len);
    if (!buf) { snprintf(err, errlen, "cannot read %s: %s", path, strerror(errno)); return false; }

    size_t node_cap = 0, leaf_cap = 0, tree_cap = 0;
    int max_feat = -1, num_class = 1, per_iter = 1;
    bool in_tree = false, average = false, ok = true;
    LgbTreeLines tl;
    memset(&tl, 0, sizeof tl);

    /* Split into lines in place; a NULL-terminated walk keeps it one pass. */
    char *line = buf;
    for (;;) {
        char *nl = strchr(line, '\n');
        if (nl) { *nl = '\0'; if (nl > line && nl[-1] == '\r') nl[-1] = '\0'; }
        const bool last = (nl == NULL);
        const bool tree_head = !strncmp(line, "Tree=", 5);
        const bool trees_end = !strcmp(line, "end of trees");

        /* A block ends at the next Tree= or at "end of trees": store it. */
        if (in_tree && (tree_head || trees_end || last)) {
            const int L = tl.num_leaves, I = L - 1;
            if (L < 1 || !tl.leaf_value) { snprintf(err, errlen, "%s: tree %d has no leaves", path, m->n_trees); ok = false; break; }
            if (tl.num_cat > 0) { snprintf(err, errlen, "%s: categorical splits are not supported (tree %d)", path, m->n_trees); ok = false; break; }
            if (tl.is_linear) { snprintf(err, errlen, "%s: linear trees are not supported (tree %d)", path, m->n_trees); ok = false; break; }
            size_t c;
            c = tree_cap; m->node_off = lgb_grow(m->node_off, &c, (size_t)m->n_trees + 2, sizeof *m->node_off);
            c = tree_cap; m->leaf_off = lgb_grow(m->leaf_off, &c, (size_t)m->n_trees + 2, sizeof *m->leaf_off);
            tree_cap = c;
            m->node_off[m->n_trees] = m->n_nodes;
            m->leaf_off[m->n_trees] = m->n_leaves;
            /* The five node arrays share one capacity: grow them together. */
            const size_t need = (size_t)m->n_nodes + (size_t)I + 1;
            c = node_cap; m->feat  = lgb_grow(m->feat,  &c, need, sizeof *m->feat);
            c = node_cap; m->thr   = lgb_grow(m->thr,   &c, need, sizeof *m->thr);
            c = node_cap; m->dtype = lgb_grow(m->dtype, &c, need, sizeof *m->dtype);
            c = node_cap; m->left  = lgb_grow(m->left,  &c, need, sizeof *m->left);
            c = node_cap; m->right = lgb_grow(m->right, &c, need, sizeof *m->right);
            node_cap = c;
            m->leaf = lgb_grow(m->leaf, &leaf_cap, (size_t)m->n_leaves + (size_t)L, sizeof *m->leaf);
            if (!lgb_doubles(tl.leaf_value, m->leaf + m->n_leaves, L) || lgb_count(tl.leaf_value) != L) {
                snprintf(err, errlen, "%s: tree %d: bad leaf_value", path, m->n_trees); ok = false; break;
            }
            if (I > 0) {
                if (!tl.split_feature || !tl.threshold || !tl.decision_type || !tl.left_child || !tl.right_child
                    || lgb_count(tl.split_feature) != I || lgb_count(tl.threshold) != I
                    || lgb_count(tl.decision_type) != I || lgb_count(tl.left_child) != I
                    || lgb_count(tl.right_child) != I) {
                    snprintf(err, errlen, "%s: tree %d: split arrays missing or of the wrong length", path, m->n_trees);
                    ok = false; break;
                }
                int32_t *dt = malloc((size_t)I * sizeof *dt);
                if (!dt) { fprintf(stderr, "lgbm: out of memory\n"); exit(1); }
                bool good = lgb_ints(tl.split_feature, m->feat + m->n_nodes, I)
                         && lgb_doubles(tl.threshold, m->thr + m->n_nodes, I)
                         && lgb_ints(tl.decision_type, dt, I)
                         && lgb_ints(tl.left_child, m->left + m->n_nodes, I)
                         && lgb_ints(tl.right_child, m->right + m->n_nodes, I);
                for (int i = 0; good && i < I; i++) {
                    m->dtype[m->n_nodes + i] = (uint8_t)dt[i];
                    if ((uint32_t)dt[i] & LGB_DT_CATEGORICAL) good = false;
                    const int32_t f = m->feat[m->n_nodes + i];
                    if (f < 0 || f > max_feat) good = false;
                    const int32_t a = m->left[m->n_nodes + i], b = m->right[m->n_nodes + i];
                    if (a >= I || b >= I || ~a >= L || ~b >= L) good = false;
                }
                free(dt);
                if (!good) { snprintf(err, errlen, "%s: tree %d: unreadable or unsupported split", path, m->n_trees); ok = false; break; }
            }
            m->n_nodes += I;
            m->n_leaves += L;
            m->n_trees++;
            memset(&tl, 0, sizeof tl);
            in_tree = false;
        }
        if (trees_end || last) break;

        const char *v;
        if (tree_head) in_tree = true;
        else if (in_tree) {
            if      ((v = lgb_val(line, "num_leaves")))    tl.num_leaves = atoi(v);
            else if ((v = lgb_val(line, "num_cat")))       tl.num_cat = atoi(v);
            else if ((v = lgb_val(line, "is_linear")))     tl.is_linear = atoi(v);
            else if ((v = lgb_val(line, "split_feature"))) tl.split_feature = v;
            else if ((v = lgb_val(line, "threshold")))     tl.threshold = v;
            else if ((v = lgb_val(line, "decision_type"))) tl.decision_type = v;
            else if ((v = lgb_val(line, "left_child")))    tl.left_child = v;
            else if ((v = lgb_val(line, "right_child")))   tl.right_child = v;
            else if ((v = lgb_val(line, "leaf_value")))    tl.leaf_value = v;
        } else {
            if      ((v = lgb_val(line, "max_feature_idx"))) max_feat = atoi(v);
            else if ((v = lgb_val(line, "num_class")))       num_class = atoi(v);
            else if ((v = lgb_val(line, "num_tree_per_iteration"))) per_iter = atoi(v);
            else if ((v = lgb_val(line, "objective"))) {
                size_t k = 0;
                while (v[k] && !isspace((unsigned char)v[k]) && k + 1 < sizeof m->objective) { m->objective[k] = v[k]; k++; }
                m->objective[k] = '\0';
            }
            else if (!strcmp(line, "average_output")) average = true;
        }
        line = nl + 1;
    }
    free(buf);
    if (ok && (num_class != 1 || per_iter != 1)) { snprintf(err, errlen, "%s: multiclass models are not supported", path); ok = false; }
    if (ok && average) { snprintf(err, errlen, "%s: random-forest (average_output) models are not supported", path); ok = false; }
    if (ok && max_feat < 0) { snprintf(err, errlen, "%s: no max_feature_idx: not a LightGBM text model?", path); ok = false; }
    if (ok && m->n_trees == 0) { snprintf(err, errlen, "%s: no trees", path); ok = false; }
    if (!ok) { lgb_free(m); return false; }
    m->n_features = max_feat + 1;
    m->node_off[m->n_trees] = m->n_nodes;   /* sentinels: tree t spans [off[t], off[t+1]) */
    m->leaf_off[m->n_trees] = m->n_leaves;
    return true;
}

/* -- Prediction ---------------------------------------------------------------- */

/* LightGBM's NumericalDecision, node by node. */
static inline int lgb_leaf_of(const LgbModel *m, int t, const float *x) {
    const int32_t base = m->node_off[t];
    if (m->node_off[t + 1] == base) return 0;       /* a one-leaf tree */
    int32_t node = 0;
    do {
        const int32_t i = base + node;
        double v = (double)x[m->feat[i]];
        const uint8_t dt = m->dtype[i];
        const unsigned miss = LGB_MISSING(dt);
        if (isnan(v) && miss != 2) v = 0.0;
        if ((miss == 1 && v >= -(double)1e-35f && v <= (double)1e-35f) || (miss == 2 && isnan(v)))
            node = (dt & LGB_DT_DEFAULT_LEFT) ? m->left[i] : m->right[i];
        else
            node = (v <= m->thr[i]) ? m->left[i] : m->right[i];
    } while (node >= 0);
    return ~node;
}

double lgb_predict_one(const LgbModel *m, const float *x) {
    double s = 0.0;
    for (int t = 0; t < m->n_trees; t++) s += m->leaf[m->leaf_off[t] + lgb_leaf_of(m, t, x)];
    return s;
}

void lgb_predict_batch(const LgbModel *m, const float *x, size_t n, size_t stride, double *out) {
    for (size_t b0 = 0; b0 < n; b0 += LGB_BLOCK) {
        const size_t b1 = b0 + LGB_BLOCK < n ? b0 + LGB_BLOCK : n;
        for (size_t r = b0; r < b1; r++) out[r] = 0.0;
        /* Tree-major: the same tree for every row of the block, then the next.
           Each row still adds its trees in tree order, so the sum is the same
           double as lgb_predict_one's. */
        for (int t = 0; t < m->n_trees; t++) {
            const double *lv = m->leaf + m->leaf_off[t];
            for (size_t r = b0; r < b1; r++) out[r] += lv[lgb_leaf_of(m, t, x + r * stride)];
        }
    }
}

/* -- Bundle -------------------------------------------------------------------- */

void lgb_bundle_free(LgbBundle *b) {
    for (int j = 0; j < b->n_terms; j++) lgb_free(&b->model[j]);
    memset(b, 0, sizeof *b);
}

bool lgb_bundle_load(LgbBundle *b, const char *path, char *err, size_t errlen) {
    memset(b, 0, sizeof *b);
    b->feature_version = -1; b->feature_count = -1; b->row_lo = b->row_hi = -1;
    snprintf(b->file, sizeof b->file, "%s", path);
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errlen, "cannot read bundle %s: %s", path, strerror(errno)); return false; }
    /* Model paths are relative to the bundle's directory. */
    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) slash[1] = '\0'; else dir[0] = '\0';

    char line[1024];
    bool hash_seen = false, rows_seen = false, ok = true;
    int lineno = 0;
    while (ok && fgets(line, sizeof line, f)) {
        lineno++;
        char *h = strchr(line, '#');
        if (h) *h = '\0';
        char key[64], a[512], c[512];
        const int n = sscanf(line, "%63s %511s %511s", key, a, c);
        if (n <= 0) continue;
        if (!strcmp(key, "feature_version") && n >= 2) b->feature_version = atoi(a);
        else if (!strcmp(key, "feature_hash") && n >= 2) { b->feature_hash = strtoull(a, NULL, 16); hash_seen = true; }
        else if (!strcmp(key, "feature_count") && n >= 2) b->feature_count = atoi(a);
        else if (!strcmp(key, "rows") && n >= 3) { b->row_lo = atoi(a); b->row_hi = atoi(c); }
        else if (!strcmp(key, "hand_coef") && n >= 2) b->hand_coef = strtod(a, NULL);
        else if (!strcmp(key, "row") && n >= 2) {
            /* row R hand c_1 .. c_n: parsed with strtod, as many numbers as terms + 1 */
            char *p = line;
            while (isspace((unsigned char)*p)) p++;
            p += 3;
            char *e;
            const long r = strtol(p, &e, 10);
            if (e == p || r < 0 || r >= LGB_MAX_ROWS) {
                snprintf(err, errlen, "%s:%d: row must be 0..%d", path, lineno, LGB_MAX_ROWS - 1); ok = false; break;
            }
            p = e;
            double v[LGB_MAX_TERMS + 1];
            int k = 0;
            for (;;) {
                const double d = strtod(p, &e);
                if (e == p) break;
                if (k == LGB_MAX_TERMS + 1) { k++; break; }
                v[k++] = d; p = e;
            }
            if (k != b->n_terms + 1) {
                snprintf(err, errlen, "%s:%d: row %ld needs %d coefficients (hand, then one per term above it), "
                         "has %d", path, lineno, r, b->n_terms + 1, k);
                ok = false; break;
            }
            b->row_set[r] = true; rows_seen = true;
            b->row_hand[r] = v[0];
            for (int j = 0; j < b->n_terms; j++) b->row_coef[r][j] = v[1 + j];
        }
        else if (!strcmp(key, "term") && n >= 3) {
            if (rows_seen) {
                snprintf(err, errlen, "%s:%d: a term line after a row line (row lines come last)", path, lineno);
                ok = false; break;
            }
            if (b->n_terms == LGB_MAX_TERMS) { snprintf(err, errlen, "%s: more than %d terms", path, LGB_MAX_TERMS); ok = false; break; }
            const int j = b->n_terms;
            b->coef[j] = strtod(a, NULL);
            if (c[0] == '/') snprintf(b->path[j], sizeof b->path[j], "%s", c);
            else snprintf(b->path[j], sizeof b->path[j], "%s%s", dir, c);
            if (!lgb_load(&b->model[j], b->path[j], err, errlen)) { ok = false; break; }
            b->n_terms++;
        }
        else { snprintf(err, errlen, "%s:%d: unknown or incomplete line '%s'", path, lineno, key); ok = false; }
    }
    fclose(f);
    if (ok && (!hash_seen || b->feature_version < 0 || b->feature_count < 0)) {
        snprintf(err, errlen, "%s: feature_version, feature_hash and feature_count are all required", path);
        ok = false;
    }
    for (int r = 0; ok && r < LGB_MAX_ROWS; r++)
        if (!b->row_set[r]) {                       /* rows without a line take the defaults */
            b->row_hand[r] = b->hand_coef;
            for (int j = 0; j < b->n_terms; j++) b->row_coef[r][j] = b->coef[j];
        }
    if (ok && b->n_terms == 0 && b->hand_coef == 0.0) {
        snprintf(err, errlen, "%s: no term and no hand_coef: it would rank everything equal", path);
        ok = false;
    }
    for (int j = 0; ok && j < b->n_terms; j++)
        if (b->model[j].n_features > b->feature_count) {
            snprintf(err, errlen, "%s: %s reads feature %d, the bundle has %d", path, b->path[j],
                     b->model[j].n_features - 1, b->feature_count);
            ok = false;
        }
    if (!ok) { lgb_bundle_free(b); return false; }
    return true;
}

const double *lgb_bundle_coefs(const LgbBundle *b, int row, double *hand) {
    if (row < 0 || row >= LGB_MAX_ROWS) { *hand = b->hand_coef; return b->coef; }
    *hand = b->row_hand[row];
    return b->row_coef[row];
}

bool lgb_bundle_row_active(const LgbBundle *b, int row) {
    double hand;
    const double *c = lgb_bundle_coefs(b, row, &hand);
    for (int j = 0; j < b->n_terms; j++) if (c[j] != 0.0) return true;
    return false;
}

void lgb_bundle_predict(const LgbBundle *b, int row, const float *x, size_t n, size_t stride,
                        double *out, double *tmp) {
    double hand;
    const double *c = lgb_bundle_coefs(b, row, &hand);
    for (size_t i = 0; i < n; i++) out[i] = 0.0;
    for (int j = 0; j < b->n_terms; j++) {
        if (c[j] == 0.0) continue;
        lgb_predict_batch(&b->model[j], x, n, stride, tmp);
        for (size_t i = 0; i < n; i++) out[i] += c[j] * tmp[i];
    }
}
