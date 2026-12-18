/*
 * lgbm_hooks.c -- the E555 side of the LightGBM experiment.
 *
 * Not a separate translation unit: E555_beamer_lightGBM.c #includes this file
 * just before the beam driver, so it sees the beamer's statics (the board
 * operations, the score parts, the backtracker) without a single one of them
 * being exported or changed. Everything here is reached through a handful of
 * calls marked LGBM in the fork, and every one of them is a no-op unless one of
 * the new flags is on: with them off the fork is byte-identical to the upstream
 * beamer (experiments/lightGBM/check.sh proves it on every change).
 *
 * WHAT LIVES HERE, in the order a run meets it
 *
 *   features   lg_features(): one board -> LG_NF float32 numbers. The ONE
 *              function behind the training logs, the model reranking and the
 *              board triage, so what the model learned from and what it is fed
 *              cannot drift apart. The names table is hashed; logs and model
 *              bundles carry the hash, and a mismatch is refused.
 *
 *   teacher    lg_teach(): --learn_dir. At each row in --learn_rows, sample L
 *              children of the deduplicated pool (before selection, so children
 *              the beam throws away are labelled too), and for each one run the
 *              beamer's own exhaustive backtracker from it to the stop row:
 *              exact counts of the boards completing every row above it, the
 *              "fertility" of the line. A deterministic sample of m of the
 *              stop-row boards it finds is then fast-dived by the end-dive
 *              engine, the "quality" of the line. Neither label depends on the
 *              beam that visited the child, so data from every round can be
 *              pooled (see README, "Teacher and student").
 *
 *   logs       nodes.f32 (one record per labelled child), boards.f32 (one per
 *              dived stop-row board, from the beam's own output and from the
 *              teacher), rows.csv, configs.tsv, meta.json. Raw outcomes only:
 *              targets, thresholds and weights are built in Python.
 *
 *   rerank     --model: after the pool is deduplicated and ranked by the hand
 *              score, the best --model_rerank x width children are rebuilt,
 *              featurised and scored by the bundle (with the coefficients of
 *              that row: a bundle may give each row its own blend, or leave a
 *              row to the hand score); the shortlist is re-sorted by the
 *              blended score, ahead of the rest. select_beam() then runs
 *              unchanged (its per-parent cap and random band included).
 *
 *   triage     --model_board: the stop-row boards are emitted (and so dived) in
 *              the order a board model gives, and --board_keep F keeps only the
 *              best share.
 */

#include <math.h>

/* -- Flags ------------------------------------------------------------------------ */

static const char *g_lg_learn_dir   = NULL;   /* --learn_dir DIR */
static int      g_lg_learn_lo = -1, g_lg_learn_hi = -1;   /* --learn_rows A-B; -1 = default */
/* --learn_per_row L1[,L2..]: children labelled at the first learn row, the
   next, ...; the last count holds for the rows above. The first learn row is
   the costly one (a row-5 child's search is ~1 M nodes, a row-6 child's ~5 k),
   and the higher rows are where survivors are rare, hence two numbers. */
#define LG_MAX_LS 8
static uint32_t g_lg_learn_Ls[LG_MAX_LS] = { 128, 512 };
static int      g_lg_learn_nL    = 2;
static uint32_t g_lg_learn_Lmax  = 512;
static uint64_t g_lg_learn_nodes = 100000000ULL;   /* --learn_nodes N */
static uint32_t g_lg_learn_m     = 4;         /* --learn_dives m */
static uint32_t g_lg_learn_boards = 2048;     /* --learn_boards B: stop-row boards logged per config */
static const char *g_lg_model_path  = NULL;   /* --model BUNDLE */
static double   g_lg_W           = 1.0;       /* --lambda_model W */
static int      g_lg_model_lo = -1, g_lg_model_hi = -1;   /* --model_rows A-B; -1 = the bundle's */
static double   g_lg_rerank      = 4.0;       /* --model_rerank R */
static double   g_lg_temp        = 0.0;       /* --model_temp T */
static const char *g_lg_board_path  = NULL;   /* --model_board BUNDLE */
static double   g_lg_board_keep  = 1.0;       /* --board_keep F */
static const char *g_lg_selftest    = NULL;   /* --model_selftest FILE.f32 */

/* "A-B" or "A" into a row range; false on anything else. */
static inline uint32_t lg_learn_L(int row) {
    int k = row - g_lg_learn_lo;
    if (k < 0) k = 0;
    if (k >= g_lg_learn_nL) k = g_lg_learn_nL - 1;
    return g_lg_learn_Ls[k];
}

/* "L1,L2,.." into the per-row counts; false on anything else. */
static bool lg_parse_counts(const char *v) {
    int n = 0;
    uint32_t mx = 0;
    while (*v) {
        char *end;
        long x = strtol(v, &end, 10);
        if (end == v || x < 1 || x > 65536 || n == LG_MAX_LS) return false;
        g_lg_learn_Ls[n++] = (uint32_t)x;
        if ((uint32_t)x > mx) mx = (uint32_t)x;
        v = end;
        if (*v == ',') v++;
        else if (*v) return false;
    }
    if (!n) return false;
    g_lg_learn_nL = n; g_lg_learn_Lmax = mx;
    return true;
}

static void lg_print_counts(FILE *f) {
    for (int k = 0; k < g_lg_learn_nL; k++) fprintf(f, "%s%u", k ? "," : "", g_lg_learn_Ls[k]);
}

static bool lg_parse_rows(const char *v, int *lo, int *hi) {
    char *end;
    long a = strtol(v, &end, 10), b = a;
    if (end == v) return false;
    if (*end == '-') { const char *w = end + 1; b = strtol(w, &end, 10); if (end == w) return false; }
    if (*end || a < 1 || b < a || b > EDGE_LEN) return false;
    *lo = (int)a; *hi = (int)b;
    return true;
}

/* -- Features --------------------------------------------------------------------- *
 * Bump LG_FEATURE_VERSION whenever a feature's MEANING changes without its name
 * changing (a new normalisation, a bug fix). Renaming, adding or removing one
 * changes the names hash on its own. */
#define LG_FEATURE_VERSION 1
#define LG_NTYPES 7

enum {
    /* context */
    LGF_ROW, LGF_ORIENT, LGF_HAND,
    /* the hand score's own parts: the next row's lookahead (child_lookahead's
       three counts), closure's two sums, the raw Mahalanobis statistic, the
       corner and reserve terms' inputs */
    LGF_LA_OK, LGF_LA_NA, LGF_LA_FB, LGF_LA_FC, LGF_LA_SUM,
    LGF_CONC, LGF_DEM, LGF_CLOSURE, LGF_D2N, LGF_CORNER, LGF_TOPFREE,
    /* colour economy: per inner colour the free half-edges S_c (they can only
       pair with each other) and the committed demands D_c, then order-free
       summaries of both */
    LGF_S0,
    LGF_D0     = LGF_S0 + NUM_INNER_COLORS,
    LGF_SMIN   = LGF_D0 + NUM_INNER_COLORS, LGF_SMAX, LGF_SSUM, LGF_SLE0, LGF_SLE2, LGF_SLE4,
    LGF_SENT, LGF_DSUM, LGF_DMAX, LGF_DRMAX,
    /* exact fits: per exposed top (columns 1..14), the unused inner (piece,
       rotation) pairs that can sit on it; summaries; the next row's first cell,
       whose left colour is already fixed by the left column */
    LGF_FIT1,
    LGF_FITMIN = LGF_FIT1 + EDGE_LEN, LGF_FITLOG, LGF_FITLE1, LGF_FITLE3, LGF_FITCELL1,
    /* the right column: edge pieces that can stand on column 15, edges left */
    LGF_COL15, LGF_TERMFREE,
    /* the leftover inner pieces by colour pattern */
    LGF_TYPE0,
    LG_NF      = LGF_TYPE0 + LG_NTYPES
};

static const char *const g_lg_type_names[LG_NTYPES] = {
    "distinct", "pair_adj", "pair_opp", "twopair_adj", "twopair_opp", "triple", "quad"
};
static char     g_lg_names[LG_NF][24];
static uint64_t g_lg_hash = 0;

static void lg_names_init(void) {
    static const char *const fixed[] = {
        "row", "orient", "hand", "la_ok", "la_log_nA", "la_log1p_fB", "la_log1p_fC", "la_sum",
        "closure_conc", "closure_dem", "closure", "d2n", "corner_steps", "top_free"
    };
    int k = 0;
    for (size_t i = 0; i < sizeof fixed / sizeof *fixed; i++) snprintf(g_lg_names[k++], 24, "%s", fixed[i]);
    for (int c = 0; c < NUM_INNER_COLORS; c++) snprintf(g_lg_names[k++], 24, "S_c%d", COLOR_MIN + c);
    for (int c = 0; c < NUM_INNER_COLORS; c++) snprintf(g_lg_names[k++], 24, "D_c%d", COLOR_MIN + c);
    static const char *const sums[] = {
        "S_min", "S_max", "S_sum", "n_S_le0", "n_S_le2", "n_S_le4", "S_entropy", "D_sum", "D_max", "DR_max"
    };
    for (size_t i = 0; i < sizeof sums / sizeof *sums; i++) snprintf(g_lg_names[k++], 24, "%s", sums[i]);
    for (int c = 1; c <= EDGE_LEN; c++) snprintf(g_lg_names[k++], 24, "fit_col%d", c);
    static const char *const fits[] = {
        "fit_min", "fit_mean_log1p", "fit_n_le1", "fit_n_le3", "fit_next_cell1", "fit_col15", "edges_free"
    };
    for (size_t i = 0; i < sizeof fits / sizeof *fits; i++) snprintf(g_lg_names[k++], 24, "%s", fits[i]);
    for (int t = 0; t < LG_NTYPES; t++) snprintf(g_lg_names[k++], 24, "left_%s", g_lg_type_names[t]);
    if (k != LG_NF) fatal("lgbm: feature names table has %d entries, the layout %d", k, LG_NF);
    /* FNV-1a over "v<version>" and the names, newline-separated: the same text
       train/lgb_data.py hashes to check a log, so the two can be compared. */
    uint64_t h = 14695981039346656037ULL;
    char head[16];
    snprintf(head, sizeof head, "v%d", LG_FEATURE_VERSION);
    for (const char *p = head; *p; p++) { h ^= (uint8_t)*p; h *= 1099511628211ULL; }
    for (int i = 0; i < LG_NF; i++) {
        h ^= (uint8_t)'\n'; h *= 1099511628211ULL;
        for (const char *p = g_lg_names[i]; *p; p++) { h ^= (uint8_t)*p; h *= 1099511628211ULL; }
    }
    g_lg_hash = h;
}

/* Piece masks, built once the seed is read: inner pieces; inner pieces with
   exactly m faces of colour c; inner pieces by colour pattern. */
static uint64_t g_lg_inner[4];
static uint64_t g_lg_cm[NUM_COLORS_TOTAL][5][4];
static uint64_t g_lg_type[LG_NTYPES][4];

static void lg_tables_init(void) {
    memset(g_lg_inner, 0, sizeof g_lg_inner);
    memset(g_lg_cm, 0, sizeof g_lg_cm);
    memset(g_lg_type, 0, sizeof g_lg_type);
    for (int i = 0; i < EXPECTED_INNER; i++) {
        const int p = g_inner_ids[i];
        const int e[4] = { g_seed_top[p], g_seed_right[p], g_seed_bottom[p], g_seed_left[p] };
        used_set(g_lg_inner, (uint16_t)p);
        for (int c = COLOR_MIN; c <= COLOR_MAX; c++) {
            int m = 0;
            for (int d = 0; d < 4; d++) m += e[d] == c;
            if (m) used_set(g_lg_cm[c][m], (uint16_t)p);
        }
        int distinct = 0;
        for (int d = 0; d < 4; d++) {
            bool seen = false;
            for (int q = 0; q < d; q++) seen |= e[q] == e[d];
            distinct += !seen;
        }
        int type;
        if (distinct == 4) type = 0;
        else if (distinct == 3) type = (e[0] == e[2] || e[1] == e[3]) ? 2 : 1;
        else if (distinct == 2) {
            const bool two_two = (e[0] == e[1] && e[2] == e[3]) || (e[1] == e[2] && e[3] == e[0])
                              || (e[0] == e[2] && e[1] == e[3]);
            type = !two_two ? 5 : (e[0] == e[2] ? 4 : 3);
        } else type = 6;
        used_set(g_lg_type[type], (uint16_t)p);
    }
}

static inline int lg_pop4(const uint64_t a[4], const uint64_t b[4]) {
    return __builtin_popcountll(a[0] & b[0]) + __builtin_popcountll(a[1] & b[1])
         + __builtin_popcountll(a[2] & b[2]) + __builtin_popcountll(a[3] & b[3]);
}

/* score_child's chain-count lookahead on a built board: the next row's
   segment-A cell and the two fan-outs, or false when the next row is provably
   dead by colours (or there is no next inner row). score_child's dead-start
   test is left out on purpose: the feature fit_next_cell1 carries it, and
   la_ok keeps the meaning it had when the feature set was defined. */
static bool lg_lookahead(const BeamEntry *t, int row, uint32_t *nA, uint64_t *fB, uint64_t *fC) {
    if (row + 1 > EDGE_LEN) return false;
    const uint8_t *rt = t->rtop;
    for (int c = 1; c <= EDGE_LEN; c++) if (!color_is_inner(rt[c])) return false;
    if (!color_is_edge_iface(rt[15])) return false;
    const int la = g_cur_left->right[row + 1];
    if (!color_is_inner(la)) return false;
    const Cell *cA = g_db[INNER_IDX(la)][INNER_IDX(rt[1])][INNER_IDX(rt[2])]
                         [INNER_IDX(rt[3])][INNER_IDX(rt[4])][rt[5]];
    if (!cA) return false;
    *fB = db_seg_fanout(rt[6], rt[7], rt[8], rt[9], rt[10]);
    if (*fB == 0) return false;
    *fC = db_seg_fanout(rt[11], rt[12], rt[13], rt[14], rt[15]);
    if (*fC == 0) return false;
    *nA = cA->n;
    return true;
}

/* The features of board t, whose rows 0..row are committed. `hand` is the
   beamer's own score of it (the pool score; 0 where there is none). Pure: it
   reads the board and the configuration, and touches no accumulator, so it may
   run on any thread at any time without changing the search. */
static void lg_features(const BeamEntry *t, int row, float hand, float *f) {
    const uint8_t *rt = t->rtop;
    uint64_t freem[4];
    for (int k = 0; k < 4; k++) freem[k] = ~t->used[k] & g_lg_inner[k];

    f[LGF_ROW]    = (float)row;
    f[LGF_ORIENT] = ENTRY_HAS_ORIENT(t) ? (float)ENTRY_ORIENT(t) : -1.0f;
    f[LGF_HAND]   = hand;

    uint32_t nA = 0; uint64_t fB = 0, fC = 0;
    const bool la = lg_lookahead(t, row, &nA, &fB, &fC);
    f[LGF_LA_OK] = la ? 1.0f : 0.0f;
    f[LGF_LA_NA] = la ? (float)log((double)nA) : 0.0f;
    f[LGF_LA_FB] = la ? (float)log1p((double)fB) : 0.0f;
    f[LGF_LA_FC] = la ? (float)log1p((double)fC) : 0.0f;
    f[LGF_LA_SUM] = f[LGF_LA_NA] + f[LGF_LA_FB] + f[LGF_LA_FC];

    /* closure_raw's two sums, kept apart (same arithmetic). */
    int S[NUM_INNER_COLORS], R[NUM_INNER_COLORS], D[NUM_INNER_COLORS];
    int sumS = 0, sumR = 0, sumD = 0;
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
        const int c = COLOR_MIN + ci;
        R[ci] = g_inner_color_total[c] - t->color_consumed[ci];
        D[ci] = t->req_exposed[ci];
        S[ci] = R[ci] - D[ci];
        sumR += R[ci]; sumS += S[ci]; sumD += D[ci];
    }
    const double logSbar = (sumS > 0) ? log((double)sumS / NUM_INNER_COLORS) : 0.0;
    const double logRbar = (sumR > 0) ? log((double)sumR / NUM_INNER_COLORS) : 0.0;
    double conc = 0.0, dem = 0.0, ent = 0.0, drmax = 0.0;
    int smin = INT32_MAX, smax = INT32_MIN, le0 = 0, le2 = 0, le4 = 0, dmax = 0;
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
        if (S[ci] > 0) conc += (double)S[ci] * (g_logtab[S[ci]] - logSbar);
        if (D[ci] > 0 && !(g_exin_dem_skip >> ci & 1u)) dem += (double)D[ci] * (g_logtab[R[ci]] - logRbar);
        if (S[ci] > 0 && sumS > 0) { const double p = (double)S[ci] / sumS; ent -= p * log(p); }
        if (S[ci] < smin) smin = S[ci];
        if (S[ci] > smax) smax = S[ci];
        le0 += S[ci] <= 0; le2 += S[ci] <= 2; le4 += S[ci] <= 4;
        if (D[ci] > dmax) dmax = D[ci];
        const double dr = (double)D[ci] / (double)(R[ci] > 0 ? R[ci] : 1);
        if (dr > drmax) drmax = dr;
        f[LGF_S0 + ci] = (float)S[ci];
        f[LGF_D0 + ci] = (float)D[ci];
    }
    f[LGF_CONC] = (float)conc;
    f[LGF_DEM] = (float)dem;
    f[LGF_CLOSURE] = (float)(0.5 * conc + dem);
    f[LGF_D2N] = (float)maha_d2n(t, row);
    f[LGF_CORNER] = g_corners_on
        ? (float)tc_step_sum(ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) : -1, t->used, t->rtop,
                             row == PUZZLE_SIDE - 4)
        : 0.0f;
    f[LGF_TOPFREE] = g_top_n ? (float)top_free(t->used) : 0.0f;
    f[LGF_SMIN] = (float)smin; f[LGF_SMAX] = (float)smax; f[LGF_SSUM] = (float)sumS;
    f[LGF_SLE0] = (float)le0;  f[LGF_SLE2] = (float)le2;  f[LGF_SLE4] = (float)le4;
    f[LGF_SENT] = (float)(ent / log((double)NUM_INNER_COLORS));
    f[LGF_DSUM] = (float)sumD; f[LGF_DMAX] = (float)dmax; f[LGF_DRMAX] = (float)drmax;

    /* Exact fits on the exposed tops: sum over m of m * |unused inner pieces
       with exactly m faces of colour b| = the (piece, rotation) pairs whose
       bottom is b. Cached per colour: 14 tops show at most 14 colours. */
    int cache[NUM_COLORS_TOTAL];
    for (int c = 0; c < NUM_COLORS_TOTAL; c++) cache[c] = -1;
    int fmin = INT32_MAX, le1 = 0, le3 = 0;
    double slog = 0.0;
    for (int k = 1; k <= EDGE_LEN; k++) {
        const int b = rt[k];
        int v = 0;
        if (color_is_inner(b)) {
            if (cache[b] < 0) {
                int s = 0;
                for (int m = 1; m <= 4; m++) s += m * lg_pop4(g_lg_cm[b][m], freem);
                cache[b] = s;
            }
            v = cache[b];
        }
        f[LGF_FIT1 + k - 1] = (float)v;
        if (v < fmin) fmin = v;
        le1 += v <= 1; le3 += v <= 3;
        slog += log1p((double)v);
    }
    f[LGF_FITMIN] = (float)fmin; f[LGF_FITLOG] = (float)(slog / EDGE_LEN);
    f[LGF_FITLE1] = (float)le1;  f[LGF_FITLE3] = (float)le3;
    int cell1 = 0;
    if (row + 1 <= EDGE_LEN) {
        const int L = g_cur_left->right[row + 1], B = rt[1];
        if (color_is_inner(L) && color_is_inner(B))
            for (int j = 0; j < g_lb_count[L][B]; j++)
                cell1 += !used_test(t->used, g_cat[g_lb_bucket[L][B][j]].piece_id);
    }
    f[LGF_FITCELL1] = (float)cell1;
    int col15 = 0, terms = 0;
    for (int j = 0; j < g_edge_term_count; j++) {
        if (used_test(t->used, g_edge_term[j].piece_id)) continue;
        terms++;
        col15 += g_edge_term[j].bottom == rt[15];
    }
    f[LGF_COL15] = (float)col15;
    f[LGF_TERMFREE] = (float)terms;
    for (int ty = 0; ty < LG_NTYPES; ty++) f[LGF_TYPE0 + ty] = (float)lg_pop4(g_lg_type[ty], freem);
}

/* -- Run state ---------------------------------------------------------------------- */

#define LG_MAX_M     16                       /* --learn_dives cap */
#define LG_SALT_SAMPLE 0x4C474D4253414D50ULL  /* "LGMBSAMP": the learn sample's stream */
#define LG_SALT_SKETCH 0x4C474D42534B4554ULL  /* ... the teacher's board sketch */
#define LG_SALT_TEMP   0x4C474D4254454D50ULL  /* ... --model_temp's noise */

/* Node records: meta columns, then the row-by-row counts, then the dives, then
   the features. The names go to meta.json; Python reads the file by them. */
enum {
    LGN_CFG, LGN_ROW, LGN_POS, LGN_KEPT, LGN_WIDTH, LGN_STRATUM, LGN_WEIGHT, LGN_HAND,
    LGN_CENSORED, LGN_NODES, LGN_FOUND,
    LGN_REACH0,                                   /* reach_r, r = 0..15 */
    LGN_NDIVED = LGN_REACH0 + PUZZLE_SIDE,
    LGN_DIVE0                                     /* then m dive scores, then LG_NF features */
};
/* Board records: a teacher board (source 1) names its child by (cfg, prow,
   pos), the key of that child's node record; a beam board (source 0) has prow
   -1 and pos its place in the stop row's ranking. */
enum { LGB_CFG, LGB_ROW, LGB_SOURCE, LGB_PROW, LGB_POS, LGB_HAND, LGB_SCORE, LGB_FEAT0 };

typedef struct {
    bool     on;
    LgbBundle b;
} LgModel;

static LgModel g_lg_node, g_lg_board;           /* --model, --model_board */
static bool    g_lg_rerank_on = false;          /* --model and W or hand_coef in play */
static DvParams g_lg_prod_dp;                   /* the run's dive settings, restored after teaching */
static bool    g_lg_prod_dp_set = false;
static FILE   *g_lg_fn = NULL, *g_lg_fb = NULL, *g_lg_frows = NULL, *g_lg_fcfg = NULL;
static uint32_t g_lg_cfg = 0;                   /* configurations seen so far (0-based index) */
static uint64_t g_lg_cfg_hash = 0;
static size_t  g_lg_ncol = 0;                   /* floats per node record */

/* The stop row of the configuration in flight, for logging its dived boards
   once dive_config() has run. */
static const BeamCtx   *g_lg_sctx = NULL;
static const BeamEntry *g_lg_sbeam = NULL;
static int             g_lg_srow = -1;
static uint32_t       *g_lg_emit = NULL;        /* keep positions, in queue order */
static uint32_t        g_lg_emit_n = 0, g_lg_emit_cap = 0;

/* Totals for the [sum] lgbm line. */
static struct {
    uint64_t children, censored, nodes, boards_found, teach_dived, logged_boards;
    uint64_t reranked, rerank_rows, triaged, triage_kept;
    double   t_teach, t_tdive, t_feat, t_pred, t_sort, t_board;
} g_lg_tot;

/* Feature buffers for the rerank and the triage, grown on demand. */
static float  *g_lg_X = NULL;
static double *g_lg_Y = NULL;
static size_t  g_lg_Xcap = 0;

static void lg_reserve(size_t n) {
    if (n <= g_lg_Xcap) return;
    size_t c = g_lg_Xcap ? g_lg_Xcap : 4096;
    while (c < n) c *= 2;
    free(g_lg_X); free(g_lg_Y);
    g_lg_X = xmalloc(c * LG_NF * sizeof *g_lg_X);
    g_lg_Y = xmalloc(c * sizeof *g_lg_Y);
    g_lg_Xcap = c;
}

static inline bool lg_in(int row, int lo, int hi) { return row >= lo && row <= hi; }

/* -- The teacher -------------------------------------------------------------------- */

/* One thread's view of the child it is labelling: a bottom-m sketch of the
   stop-row boards found above it -- the m boards with the smallest keys, where
   a key hashes the rows the search added. The set kept depends only on the set
   of boards found, never on the order the search met them, so the sample is
   deterministic and uniform at random over the child's completions. */
typedef struct {
    int       child_row;
    uint32_t  m, n;
    uint64_t  salt;
    uint64_t  key[LG_MAX_M];
    RowChoice rows[LG_MAX_M][EDGE_LEN];
    BeamEntry board[LG_MAX_M];
    char      pad[64];                          /* threads never share a line */
} LgSketch;

static LgSketch *g_lg_sk = NULL;
static int       g_lg_nsk = 0;

/* Called by bt_close_row at the stop row while g_lg_teacher is set: the board
   is counted there already (x->fill), here it may join the sketch. */
static void lg_teacher_board(const RowChoice *rows, const BeamEntry *t, int row) {
    LgSketch *s = &g_lg_sk[omp_get_thread_num()];
    if (!s->m) return;
    uint64_t h = s->salt;
    for (int r = s->child_row + 1; r <= row; r++) {
        for (int i = 0; i < EDGE_LEN; i++) { h ^= rows[r].ci[i]; h *= 1099511628211ULL; }
        h ^= rows[r].rterm; h *= 1099511628211ULL;
    }
    h = splitmix64(h);
    uint32_t slot;
    if (s->n < s->m) slot = s->n++;
    else {
        slot = 0;
        for (uint32_t i = 1; i < s->n; i++) if (s->key[i] > s->key[slot]) slot = i;
        if (h >= s->key[slot]) return;
    }
    s->key[slot] = h;
    memcpy(s->rows[slot], rows, sizeof s->rows[slot]);
    s->board[slot] = *t;
}

/* The backtracker's per-thread contexts, made exactly as backtrack_emit makes
   them (it then finds them ready). */
static void lg_bt_ensure(int nt) {
    if (g_bt_nctx >= nt) return;
    g_bt_ctx = xrealloc(g_bt_ctx, (size_t)nt * sizeof *g_bt_ctx);
    const int have = g_bt_nctx;
    for (int t = have; t < nt; t++) g_bt_ctx[t] = NULL;
    #pragma omp parallel num_threads(nt)
    {
        const int t = omp_get_thread_num();
        if (t >= have && t < nt) {
            BtCtx *c = xmalloc(sizeof(BtCtx));
            memset(c, 0, sizeof(BtCtx));
            g_bt_ctx[t] = c;
        }
    }
    for (int t = have; t < nt; t++)
        if (!g_bt_ctx[t]) { g_bt_ctx[t] = xmalloc(sizeof(BtCtx)); memset(g_bt_ctx[t], 0, sizeof(BtCtx)); }
    g_bt_nctx = nt;
    omp_init_lock(&g_bt.qlock);
    omp_init_lock(&g_bt.commit);
}

/* One labelled child while its batch is in flight. */
typedef struct {
    uint32_t  pos, stratum;
    float     weight, hand;
    bool      censored;
    uint64_t  nodes;
    uint64_t  fill[PUZZLE_SIDE];
    uint32_t  nb;
    RowChoice rows[LG_MAX_M][EDGE_LEN];
    BeamEntry board[LG_MAX_M];
    int       dive[LG_MAX_M];
    float     feat[LG_NF];
} LgChild;

static LgChild *g_lg_kids = NULL;
static uint32_t g_lg_kids_cap = 0;

/* Choose up to L of the row's kept children in three strata, uniformly within
   each, from the configuration's own stream:
     0  the positions the beam would keep by the hand score   [0, width)      3/8 of L
     1  the rest of the --model_rerank shortlist              [width, R x width)  3/8
     2  the tail, which no rerank can lift                    [R x width, kept)   1/4
   The model's whole decision lives in strata 0 and 1, so they get the sample
   and its weights stay small; the tail is there for the boosters to see what
   lies beyond. A stratum smaller than its quota is taken whole and its unused
   quota passes to the next one (then back to the first). weight = stratum size
   / children drawn from it, so a weighted sum over the sample estimates the sum
   over the pool. R = --model_rerank (4 by default; 0 = no shortlist: two strata). */
static uint32_t lg_sample(uint32_t kept, uint32_t width, int row, LgChild *out) {
    const uint32_t L = lg_learn_L(row);
    const double R = g_lg_rerank > 1.0 ? g_lg_rerank : 1.0;
    uint64_t b1 = width < kept ? width : kept;
    uint64_t b2 = (uint64_t)ceil(R * (double)width);
    if (b2 > kept) b2 = kept;
    const uint32_t lo[3] = { 0, (uint32_t)b1, (uint32_t)b2 };
    const uint32_t size[3] = { (uint32_t)b1, (uint32_t)(b2 - b1), (uint32_t)(kept - b2) };
    uint32_t q[3] = { 3 * L / 8, 3 * L / 8, 0 };
    q[2] = L - q[0] - q[1];
    for (int pass = 0; pass < 2; pass++)              /* move unused quota on, then around */
        for (int st = 0; st < 3; st++)
            if (q[st] > size[st]) { q[(st + 1) % 3] += q[st] - size[st]; q[st] = size[st]; }
    RNG r = rng_for(g_lg_cfg_hash ^ LG_SALT_SAMPLE, (uint32_t)row, 0x1EA3u, 7u);
    uint32_t n = 0;
    for (int st = 0; st < 3; st++) {
        if (!q[st]) continue;
        const uint32_t first = n;
        if (q[st] >= size[st]) for (uint32_t i = 0; i < size[st]; i++) out[n++].pos = lo[st] + i;
        else
            while (n - first < q[st]) {           /* rejection: q is small, size is not */
                const uint32_t p = lo[st] + rng_uniform(&r, size[st]);
                bool dup = false;
                for (uint32_t j = first; j < n && !dup; j++) dup = out[j].pos == p;
                if (!dup) out[n++].pos = p;
            }
        for (uint32_t j = first; j < n; j++) {
            out[j].stratum = (uint32_t)st;
            out[j].weight = (float)size[st] / (float)(n - first);
        }
    }
    return n;
}

/* Label n sampled children of this row: the exhaustive search to the stop row
   from each, then fast dives of their sketched boards. */
static void lg_teach(BeamCtx *ctx, const BeamEntry *beam, int row, uint32_t n, double deadline,
                     uint64_t *nodes_out, uint32_t *censored_out) {
    const int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    const int S = (int)g_stop_row;
    lg_bt_ensure(nt);
    if (g_lg_nsk < nt) {
        g_lg_sk = xrealloc(g_lg_sk, (size_t)nt * sizeof *g_lg_sk);
        g_lg_nsk = nt;
    }
    const double t0 = omp_get_wtime();
    g_bt.abort = false;
    g_lg_node_cap = g_lg_learn_nodes;
    g_lg_teacher = true;
    #pragma omp parallel for schedule(dynamic, 1) num_threads(nt)
    for (uint32_t i = 0; i < n; i++) {
        const int th = omp_get_thread_num();
        BtCtx *x = g_bt_ctx[th];
        LgSketch *s = &g_lg_sk[th];
        LgChild *k = &g_lg_kids[i];
        const PoolEntry *pe = &ctx->pool[ctx->keep[k->pos]];
        collect_rows(ctx, &beam[pe->parent], x->rows);
        x->rows[row] = pe->mv;
        BeamEntry *r = &x->lvl[row];
        *r = beam[pe->parent];
        commit_row(r, row, &pe->mv);
        r->depth = (uint16_t)row; r->flags = pe->flags;
        k->hand = pe->score;
        lg_features(r, row, pe->score, k->feat);

        /* A fresh job: what bt_run_job sets, minus the output and the hand-offs
           (split_max -1: one child is one sequential search, so its counts and
           its node budget are exact and thread-count free). */
        x->nodes = 0;
        memset(x->fill, 0, sizeof x->fill);
        x->deadline = deadline; x->root = i;
        x->ref_ok = false; x->brk_col = -1;
        if (x->col) col_forget(x->col);
        x->abort = false;
        x->split_max = -1;
        x->root_row = row;
        s->child_row = row; s->m = g_lg_learn_m; s->n = 0;
        s->salt = splitmix64(g_lg_cfg_hash ^ LG_SALT_SKETCH ^ ((uint64_t)row << 40) ^ k->pos);
        if (row < S && !(g_corners_on && !bt_corners_ok(x, row, r))) bt_row(x, row + 1);
        k->nodes = x->nodes;
        k->censored = x->abort;
        memcpy(k->fill, x->fill, sizeof k->fill);
        k->nb = s->n;
        for (uint32_t b = 0; b < s->n; b++) {
            memcpy(k->rows[b], s->rows[b], sizeof k->rows[b]);
            k->board[b] = s->board[b];
            k->dive[b] = -1;
        }
    }
    g_lg_teacher = false;
    g_bt.abort = false;
    const double t1 = omp_get_wtime();
    g_lg_tot.t_teach += t1 - t0;

    /* The fast dives: their own settings (every board dived alike, no polish,
       nothing kept or written), then the run's settings back. Dive streams are
       keyed by the board and the master seed, so this batch leaves the run's own
       dives exactly as they would have been. */
    uint32_t queued = 0;
    for (uint32_t i = 0; i < n; i++) queued += g_lg_kids[i].nb;
    if (queued && g_lg_prod_dp_set) {
        DvParams tp = g_lg_prod_dp;
        tp.emit_score = 0;          /* stage 2 for every board: a label must not depend on its batch */
        tp.polish = -1;
        tp.corner_seeds = 0; tp.seed_corners = false;
        tp.max_written = 0;
        tp.deadline = deadline;
        dv_init(&tp);
        dv_keeping(false);
        dv_frame(!g_free_edges && !g_random_edges && !g_unlock_right && !g_sb_K);
        char slot[DIVE_SLOT_BYTES];
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t b = 0; b < g_lg_kids[i].nb; b++) {
                const BeamEntry *bd = &g_lg_kids[i].board[b];
                uint16_t sc;
                prepare_board(g_lg_kids[i].rows[b], S, ENTRY_HAS_ORIENT(bd) ? (int)ENTRY_ORIENT(bd) : -1,
                              NULL, slot, &sc);
                uint16_t pid[NUM_PIECES];
                memcpy(pid, slot, sizeof pid);
                dv_add(pid, (const uint8_t *)slot + sizeof pid);
            }
        const bool verbose = g_verbose;
        g_verbose = false;                      /* no [dive] line per teacher batch */
        dv_run("lgbm_teacher");
        g_verbose = verbose;
        size_t q = 0;
        uint16_t pid[NUM_PIECES]; uint8_t rot[NUM_PIECES];
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t b = 0; b < g_lg_kids[i].nb; b++) g_lg_kids[i].dive[b] = dv_result(q++, pid, rot);
        dv_init(&g_lg_prod_dp);
        dv_keeping(true);
        g_lg_tot.teach_dived += queued;
    }
    g_lg_tot.t_tdive += omp_get_wtime() - t1;

    uint64_t nodes = 0; uint32_t cens = 0;
    for (uint32_t i = 0; i < n; i++) { nodes += g_lg_kids[i].nodes; cens += g_lg_kids[i].censored; }
    *nodes_out = nodes; *censored_out = cens;
}

/* Write the labelled children of this row: one node record each, and one board
   record per dived sketch board (source 1). */
static void lg_write_children(int row, uint32_t n, uint32_t kept, uint32_t width) {
    float *rec = xmalloc(g_lg_ncol * sizeof *rec);
    float brec[LGB_FEAT0 + LG_NF];
    for (uint32_t i = 0; i < n; i++) {
        const LgChild *k = &g_lg_kids[i];
        for (size_t c = 0; c < g_lg_ncol; c++) rec[c] = 0.0f;
        rec[LGN_CFG] = (float)g_lg_cfg; rec[LGN_ROW] = (float)row; rec[LGN_POS] = (float)k->pos;
        rec[LGN_KEPT] = (float)kept; rec[LGN_WIDTH] = (float)width;
        rec[LGN_STRATUM] = (float)k->stratum; rec[LGN_WEIGHT] = k->weight; rec[LGN_HAND] = k->hand;
        rec[LGN_CENSORED] = k->censored ? 1.0f : 0.0f; rec[LGN_NODES] = (float)k->nodes;
        rec[LGN_FOUND] = (float)k->fill[g_stop_row];
        for (int r = 0; r < PUZZLE_SIDE; r++) rec[LGN_REACH0 + r] = (float)k->fill[r];
        uint32_t dived = 0;
        for (uint32_t b = 0; b < g_lg_learn_m; b++) {
            const int d = b < k->nb ? k->dive[b] : -1;
            rec[LGN_DIVE0 + b] = (float)d;
            dived += d >= 0;
        }
        rec[LGN_NDIVED] = (float)dived;
        memcpy(rec + LGN_DIVE0 + g_lg_learn_m, k->feat, LG_NF * sizeof(float));
        fwrite(rec, sizeof *rec, g_lg_ncol, g_lg_fn);
        for (uint32_t b = 0; b < k->nb; b++) {
            if (k->dive[b] < 0) continue;
            brec[LGB_CFG] = (float)g_lg_cfg; brec[LGB_ROW] = (float)g_stop_row;
            brec[LGB_SOURCE] = 1.0f; brec[LGB_PROW] = (float)row; brec[LGB_POS] = (float)k->pos;
            brec[LGB_HAND] = 0.0f; brec[LGB_SCORE] = (float)k->dive[b];
            lg_features(&k->board[b], (int)g_stop_row, 0.0f, brec + LGB_FEAT0);
            fwrite(brec, sizeof(float), LGB_FEAT0 + LG_NF, g_lg_fb);
            g_lg_tot.logged_boards++;
        }
        g_lg_tot.children++;
        g_lg_tot.censored += k->censored;
        g_lg_tot.nodes += k->nodes;
        g_lg_tot.boards_found += k->fill[g_stop_row];
    }
    free(rec);
}

/* -- Scoring with a bundle ----------------------------------------------------------- */

/* Rebuild keep[0..M) of this row, featurise them into g_lg_X, and leave the
   bundle's model part of each in g_lg_Y. */
static void lg_score_kept(const BeamCtx *ctx, const BeamEntry *beam, int row, uint32_t M,
                          const LgbBundle *b) {
    const int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    lg_reserve(M);
    const double t0 = omp_get_wtime();
    #pragma omp parallel for schedule(static) num_threads(nt)
    for (uint32_t i = 0; i < M; i++) {
        const PoolEntry *pe = &ctx->pool[ctx->keep[i]];
        BeamEntry c = beam[pe->parent];
        commit_row(&c, row, &pe->mv);
        c.depth = (uint16_t)row; c.flags = pe->flags;
        lg_features(&c, row, pe->score, g_lg_X + (size_t)i * LG_NF);
    }
    const double t1 = omp_get_wtime();
    const size_t blocks = ((size_t)M + LGB_BLOCK - 1) / LGB_BLOCK;
    #pragma omp parallel for schedule(dynamic, 4) num_threads(nt)
    for (size_t bk = 0; bk < blocks; bk++) {
        double tmp[LGB_BLOCK];
        const size_t b0 = bk * LGB_BLOCK, nb = (size_t)M - b0 < LGB_BLOCK ? (size_t)M - b0 : LGB_BLOCK;
        lgb_bundle_predict(b, row, g_lg_X + b0 * LG_NF, nb, LG_NF, g_lg_Y + b0, tmp);
    }
    g_lg_tot.t_feat += t1 - t0;
    g_lg_tot.t_pred += omp_get_wtime() - t1;
}

/* Write score[i] into the pool for keep[0..M) and re-sort that prefix, best
   first; ties fall to pool_entry_cmp as everywhere else, so a seeded run
   repeats. */
static void lg_resort(BeamCtx *ctx, uint32_t M) {
    const int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    const double t0 = omp_get_wtime();
    g_rank_pool = ctx->pool;
    for (uint32_t i = 0; i < M; i++) {
        ctx->srt[i].score = (float)g_lg_Y[i];
        ctx->srt[i].idx = ctx->keep[i];
        ctx->pool[ctx->keep[i]].score = (float)g_lg_Y[i];
    }
    sort_recs_desc(ctx->srt, ctx->srt_tmp, M, nt);
    for (uint32_t i = 0; i < M; i++) ctx->keep[i] = ctx->srt[i].idx;
    g_lg_tot.t_sort += omp_get_wtime() - t0;
}

/* --model on a row: blend the bundle into the shortlist's scores and re-sort. */
static void lg_rerank(BeamCtx *ctx, const BeamEntry *beam, int row, uint32_t M) {
    const LgbBundle *b = &g_lg_node.b;
    double hand;
    (void)lgb_bundle_coefs(b, row, &hand);
    lg_score_kept(ctx, beam, row, M, b);
    for (uint32_t i = 0; i < M; i++) {
        const PoolEntry *pe = &ctx->pool[ctx->keep[i]];
        double s = hand * (double)pe->score + g_lg_W * g_lg_Y[i];
        if (g_lg_temp > 0.0) {
            RNG r = rng_for(g_lg_cfg_hash ^ LG_SALT_TEMP, (uint32_t)row, (uint32_t)pe->sig,
                            (uint32_t)(pe->sig >> 32));
            s += g_lg_temp * gumbel_noise(&r);
        }
        g_lg_Y[i] = s;
    }
    lg_resort(ctx, M);
    g_lg_tot.reranked += M;
    g_lg_tot.rerank_rows++;
}

/* -- The hooks ------------------------------------------------------------------------ */

static void lg_config_begin(uint64_t cfg_hash) {
    g_lg_cfg_hash = cfg_hash;
    g_lg_sctx = NULL; g_lg_sbeam = NULL; g_lg_srow = -1; g_lg_emit_n = 0;
    if (g_lg_fcfg) {
        fprintf(g_lg_fcfg, "%u\t%s\t%016llx\n", g_lg_cfg, g_config_id_str, (unsigned long long)cfg_hash);
    }
}

/* --model on a row: rerank the shortlist, if the row is in the model's rows,
   binds, and the bundle gives it a term. */
static void lg_row_rerank(BeamCtx *ctx, const BeamEntry *beam, int row, uint32_t kept, uint64_t width) {
    if (g_lg_rerank_on && lg_in(row, g_lg_model_lo, g_lg_model_hi) && kept > width
        && lgb_bundle_row_active(&g_lg_node.b, row)) {
        uint64_t M = g_lg_rerank > 0.0 ? (uint64_t)ceil(g_lg_rerank * (double)width) : kept;
        if (M > kept) M = kept;
        lg_rerank(ctx, beam, row, (uint32_t)M);
    }
}

/* After the row's pool is deduplicated and ranked: label a sample of it
   (--learn_dir), then rerank it (--model). Labelling comes first so that a
   record's `pos` and `hand` are always the hand score's rank and value, in
   every round, whichever beam is running. Neither step changes how many
   children the row keeps. bt_row: this is the --backtrack_row row, whose
   selection keeps --backtrack_row_factor x width roots. */
static void lg_row(BeamCtx *ctx, const BeamEntry *beam, int row, uint32_t kept, uint64_t pool_n,
                   bool bt_row, double deadline) {
    const uint64_t width = (bt_row ? (uint64_t)g_bt_factor : 1u) * beam_eff_K(row);
    if (!g_lg_fn || !lg_in(row, g_lg_learn_lo, g_lg_learn_hi) || (uint32_t)row >= g_stop_row) {
        lg_row_rerank(ctx, beam, row, kept, width);
        return;
    }
    if (g_lg_kids_cap < g_lg_learn_Lmax) {
        free(g_lg_kids);
        g_lg_kids = xmalloc((size_t)g_lg_learn_Lmax * sizeof *g_lg_kids);
        g_lg_kids_cap = g_lg_learn_Lmax;
    }
    const uint32_t w32 = width > UINT32_MAX ? UINT32_MAX : (uint32_t)width;
    const uint32_t n = lg_sample(kept, w32, row, g_lg_kids);
    const double t0 = omp_get_wtime();
    uint64_t nodes = 0; uint32_t cens = 0;
    lg_teach(ctx, beam, row, n, deadline, &nodes, &cens);
    const double dt = omp_get_wtime() - t0;
    lg_write_children(row, n, kept, w32);
    uint64_t found = 0; uint32_t alive = 0;
    for (uint32_t i = 0; i < n; i++) { found += g_lg_kids[i].fill[g_stop_row]; alive += g_lg_kids[i].fill[g_stop_row] > 0; }
    fprintf(g_lg_frows, "%u,%s,%d,%" PRIu64 ",%u,%u,%d,%u,%" PRIu64 ",%u,%u,%" PRIu64 ",%.3f\n",
            g_lg_cfg, g_config_id_str, row, pool_n, kept, w32, kept > w32, n, nodes, cens, alive, found, dt);
    if (g_verbose) {
        printf("[lgbm] %s row=%d labelled=%u (pool %u, width %u) reach_stop=%u boards=%" PRIu64
               " nodes=%" PRIu64 " censored=%u t=%.2fs\n",
               g_config_id_str, row, n, kept, w32, alive, found, nodes, cens, dt);
        fflush(stdout);
    }
    lg_row_rerank(ctx, beam, row, kept, width);
}

/* Before the stop row is emitted: with --model_board, emit (and so dive) the
   boards best first by the board model, and keep only --board_keep of them.
   Returns how many of ctx->keep the emission should walk. */
static uint32_t lg_stop_row(BeamCtx *ctx, const BeamEntry *beam, uint32_t kept, int row) {
    g_lg_sctx = ctx; g_lg_sbeam = beam; g_lg_srow = row; g_lg_emit_n = 0;
    if (!g_lg_board.on || !kept) return kept;
    const double t0 = omp_get_wtime();
    const LgbBundle *b = &g_lg_board.b;
    double hand;
    (void)lgb_bundle_coefs(b, row, &hand);
    lg_score_kept(ctx, beam, row, kept, b);
    for (uint32_t i = 0; i < kept; i++)
        g_lg_Y[i] = hand * (double)ctx->pool[ctx->keep[i]].score + g_lg_Y[i];
    lg_resort(ctx, kept);
    uint32_t keep_n = (uint32_t)ceil(g_lg_board_keep * (double)kept);
    if (keep_n < 1) keep_n = 1;
    if (keep_n > kept) keep_n = kept;
    g_lg_tot.triaged += kept; g_lg_tot.triage_kept += keep_n;
    g_lg_tot.t_board += omp_get_wtime() - t0;
    return keep_n;
}

/* emit_stop_row queued the board at keep position p (queue order = the order
   of these calls, which is the dive engine's dv_result index). */
static void lg_emitted(uint32_t keep_pos) {
    if (g_lg_emit_n == g_lg_emit_cap) {
        g_lg_emit_cap = g_lg_emit_cap ? 2 * g_lg_emit_cap : 4096;
        g_lg_emit = xrealloc(g_lg_emit, (size_t)g_lg_emit_cap * sizeof *g_lg_emit);
    }
    g_lg_emit[g_lg_emit_n++] = keep_pos;
}

/* After dive_config(): log the configuration's dived stop-row boards (source
   0), up to --learn_boards of them, evenly spaced over the emission order. */
static void lg_config_end(void) {
    if (g_lg_fb && g_lg_sctx && g_lg_emit_n && g_end_dive) {
        const uint32_t n = g_lg_emit_n, take = n < g_lg_learn_boards ? n : g_lg_learn_boards;
        float rec[LGB_FEAT0 + LG_NF];
        uint16_t pid[NUM_PIECES]; uint8_t rot[NUM_PIECES];
        for (uint32_t j = 0; j < take; j++) {
            const uint32_t q = (uint32_t)((uint64_t)j * n / take);
            const int sc = dv_result(q, pid, rot);
            if (sc < 0) continue;
            const PoolEntry *pe = &g_lg_sctx->pool[g_lg_sctx->keep[g_lg_emit[q]]];
            BeamEntry c = g_lg_sbeam[pe->parent];
            commit_row(&c, g_lg_srow, &pe->mv);
            c.depth = (uint16_t)g_lg_srow; c.flags = pe->flags;
            rec[LGB_CFG] = (float)g_lg_cfg; rec[LGB_ROW] = (float)g_lg_srow;
            rec[LGB_SOURCE] = 0.0f; rec[LGB_PROW] = -1.0f; rec[LGB_POS] = (float)g_lg_emit[q];
            rec[LGB_HAND] = pe->score; rec[LGB_SCORE] = (float)sc;
            lg_features(&c, g_lg_srow, pe->score, rec + LGB_FEAT0);
            fwrite(rec, sizeof(float), LGB_FEAT0 + LG_NF, g_lg_fb);
            g_lg_tot.logged_boards++;
        }
    }
    if (g_lg_fn) { fflush(g_lg_fn); fflush(g_lg_fb); fflush(g_lg_frows); fflush(g_lg_fcfg); }
    g_lg_sctx = NULL; g_lg_emit_n = 0;
    g_lg_cfg++;
}

/* -- Start-up ------------------------------------------------------------------------- */

static void lg_load_bundle(LgModel *m, const char *path, const char *flag) {
    char err[512];
    if (!lgb_bundle_load(&m->b, path, err, sizeof err)) fatal("%s: %s", flag, err);
    if (m->b.feature_version != LG_FEATURE_VERSION || m->b.feature_hash != g_lg_hash
        || m->b.feature_count != LG_NF)
        fatal("%s %s: trained on features v%d hash %016llx (%d), this binary computes v%d hash %016llx (%d)",
              flag, path, m->b.feature_version, (unsigned long long)m->b.feature_hash, m->b.feature_count,
              LG_FEATURE_VERSION, (unsigned long long)g_lg_hash, LG_NF);
    m->on = true;
}

/* --model_selftest FILE.f32: the raw scores of a float32 feature file (LG_NF
   columns per row), for train/lgb_parity.py to compare with Python. One line
   per row: each term's raw score, then the bundle's model part with its default
   coefficients (row lines only re-weigh the same terms). No database. */
static int lg_selftest(void) {
    lg_names_init();
    const char *path = g_lg_model_path ? g_lg_model_path : g_lg_board_path;
    if (!path) fatal("--model_selftest needs --model or --model_board");
    LgModel m;
    memset(&m, 0, sizeof m);
    lg_load_bundle(&m, path, g_lg_model_path ? "--model" : "--model_board");
    FILE *f = fopen(g_lg_selftest, "rb");
    if (!f) fatal("--model_selftest: cannot read %s", g_lg_selftest);
    float x[LG_NF];
    size_t rows = 0;
    while (fread(x, sizeof(float), LG_NF, f) == LG_NF) {
        double sum = 0.0;
        for (int j = 0; j < m.b.n_terms; j++) {
            const double r = lgb_predict_one(&m.b.model[j], x);
            printf("%.17g ", r);
            sum += m.b.coef[j] * r;
        }
        printf("%.17g\n", sum);
        rows++;
    }
    fclose(f);
    fprintf(stderr, "[lgbm] selftest: %zu rows, %d term(s), %d features\n", rows, m.b.n_terms, LG_NF);
    lgb_bundle_free(&m.b);
    return 0;
}

/* After dv_init: the run's own dive settings, to restore after each teacher
   batch. */
static void lg_dive_params(const DvParams *dp) { g_lg_prod_dp = *dp; g_lg_prod_dp_set = true; }

static void lg_json_str(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') fputc('\\', f);
        if ((unsigned char)*s < 0x20) { fprintf(f, "\\u%04x", (unsigned char)*s); continue; }
        fputc(*s, f);
    }
    fputc('"', f);
}

/* Once, after the database and the dive engine are ready. */
static void lg_init(int argc, char **argv) {
    lg_names_init();
    lg_tables_init();
    const int S = (int)g_stop_row;
    if (g_lg_model_path) {
        lg_load_bundle(&g_lg_node, g_lg_model_path, "--model");
        if (g_lg_model_lo < 0) { g_lg_model_lo = g_lg_node.b.row_lo; g_lg_model_hi = g_lg_node.b.row_hi; }
        if (g_lg_model_lo < 1) fatal("--model %s names no rows: pass --model_rows", g_lg_model_path);
        /* W = 0 switches the reranking off outright (the hand coefficient alone
           would only rescale the hand score, an order-preserving change that
           still costs the features): that is what makes --lambda_model 0
           byte-identical to no --model at all. */
        g_lg_rerank_on = g_lg_W != 0.0;
    }
    if (g_lg_board_path) lg_load_bundle(&g_lg_board, g_lg_board_path, "--model_board");
    if (g_lg_learn_dir) {
        if (!g_end_dive) fatal("--learn_dir labels with the dives: it needs --end_dive M");
        if (g_incomplete_top || g_sb_K || g_cb_C || g_unlock_right || g_hinges)
            fatal("--learn_dir: not with --incomplete_top, --sideburns, --center_block, "
                  "--backtrack_unlock_right or --emit_hinges");
        if (g_lg_learn_m > LG_MAX_M) fatal("--learn_dives is at most %d", LG_MAX_M);
        if (g_lg_learn_lo < 0) { g_lg_learn_lo = S - 1 < 5 ? 1 : 5; g_lg_learn_hi = S - 1; }
        if (g_lg_learn_hi >= S) g_lg_learn_hi = S - 1;
        /* Above --backtrack_row the exhaustive search runs, not the beam: no pool to sample. */
        if (g_backtrack_row && g_lg_learn_hi > (int)g_backtrack_row) g_lg_learn_hi = (int)g_backtrack_row;
        if (g_lg_learn_lo > g_lg_learn_hi) fatal("--learn_rows: no beam row in %d..%d", g_lg_learn_lo, g_lg_learn_hi);
        if (mkdir(g_lg_learn_dir, 0777) != 0 && errno != EEXIST)
            fatal("--learn_dir %s: %s", g_lg_learn_dir, strerror(errno));
        char p[1200];
        g_lg_ncol = LGN_DIVE0 + g_lg_learn_m + LG_NF;
        /* Every file is opened for append, so several runs (and --resume) can
           share a directory; meta.json must then agree, and is checked. */
        snprintf(p, sizeof p, "%s/meta.json", g_lg_learn_dir);
        FILE *old = fopen(p, "r");
        if (old) {
            char buf[256]; bool same = false;
            char want[64]; snprintf(want, sizeof want, "\"feature_hash\": \"%016llx\"", (unsigned long long)g_lg_hash);
            char wantm[64]; snprintf(wantm, sizeof wantm, "\"learn_dives\": %u,", g_lg_learn_m);
            bool hash_ok = false, m_ok = false;
            while (fgets(buf, sizeof buf, old)) { hash_ok |= strstr(buf, want) != NULL; m_ok |= strstr(buf, wantm) != NULL; }
            fclose(old);
            same = hash_ok && m_ok;
            if (!same) fatal("--learn_dir %s holds logs with other features or --learn_dives: use a new directory",
                             g_lg_learn_dir);
        }
        FILE *mf = fopen(p, "w");
        if (!mf) fatal("--learn_dir: cannot write %s", p);
        /* format 2: three sample strata around the --model_rerank shortlist
           (format 1 had two: the kept top and everything else). */
        fprintf(mf, "{\n  \"format\": 2,\n  \"sample_shortlist\": %g,\n  \"feature_version\": %d,\n"
                "  \"feature_hash\": \"%016llx\",\n",
                g_lg_rerank > 1.0 ? g_lg_rerank : 1.0, LG_FEATURE_VERSION, (unsigned long long)g_lg_hash);
        fprintf(mf, "  \"feature_count\": %d,\n  \"learn_dives\": %u,\n  \"stop_row\": %d,\n  \"end_dive\": %u,\n",
                LG_NF, g_lg_learn_m, S, g_end_dive);
        fprintf(mf, "  \"learn_rows\": [%d, %d],\n  \"learn_per_row\": [", g_lg_learn_lo, g_lg_learn_hi);
        lg_print_counts(mf);
        fprintf(mf, "],\n  \"learn_nodes\": %" PRIu64 ",\n", g_lg_learn_nodes);
        fprintf(mf, "  \"rng_seed\": %" PRIu64 ",\n  \"cmd\": ", g_master_seed);
        {
            char cmd[8192]; size_t o = 0;
            for (int a = 0; a < argc && o + 2 < sizeof cmd; a++)
                o += (size_t)snprintf(cmd + o, sizeof cmd - o, "%s%s", a ? " " : "", argv[a]);
            lg_json_str(mf, cmd);
        }
        fprintf(mf, ",\n  \"node_columns\": [");
        static const char *const nm[] = { "cfg", "row", "pos", "kept", "width", "stratum", "weight", "hand",
                                          "censored", "nodes", "found" };
        int k = 0;
        for (size_t i = 0; i < sizeof nm / sizeof *nm; i++) fprintf(mf, "%s\"%s\"", k++ ? ", " : "", nm[i]);
        for (int r = 0; r < PUZZLE_SIDE; r++) fprintf(mf, ", \"reach_%d\"", r);
        fprintf(mf, ", \"n_dived\"");
        for (uint32_t b = 0; b < g_lg_learn_m; b++) fprintf(mf, ", \"dive_%u\"", b);
        for (int i = 0; i < LG_NF; i++) fprintf(mf, ", \"f:%s\"", g_lg_names[i]);
        fprintf(mf, "],\n  \"board_columns\": [\"cfg\", \"row\", \"source\", \"prow\", \"pos\", \"hand\", \"score\"");
        for (int i = 0; i < LG_NF; i++) fprintf(mf, ", \"f:%s\"", g_lg_names[i]);
        fprintf(mf, "],\n  \"feature_names\": [");
        for (int i = 0; i < LG_NF; i++) fprintf(mf, "%s\"%s\"", i ? ", " : "", g_lg_names[i]);
        fprintf(mf, "]\n}\n");
        fclose(mf);
        snprintf(p, sizeof p, "%s/nodes.f32", g_lg_learn_dir);  g_lg_fn = fopen(p, "ab");
        snprintf(p, sizeof p, "%s/boards.f32", g_lg_learn_dir); g_lg_fb = fopen(p, "ab");
        snprintf(p, sizeof p, "%s/rows.csv", g_lg_learn_dir);
        bool fresh = access(p, F_OK) != 0;
        g_lg_frows = fopen(p, "a");
        if (g_lg_frows && fresh)
            fprintf(g_lg_frows, "cfg,config,row,cands,kept,width,binding,labelled,nodes,censored,"
                                "reach_stop,boards,seconds\n");
        snprintf(p, sizeof p, "%s/configs.tsv", g_lg_learn_dir); g_lg_fcfg = fopen(p, "a");
        if (!g_lg_fn || !g_lg_fb || !g_lg_frows || !g_lg_fcfg) fatal("--learn_dir %s: cannot open the logs", g_lg_learn_dir);
        /* A directory shared by several runs: continue the config numbering. */
        g_lg_cfg = 0;
        snprintf(p, sizeof p, "%s/configs.tsv", g_lg_learn_dir);
        FILE *cf = fopen(p, "r");
        if (cf) { char buf[512]; while (fgets(buf, sizeof buf, cf)) g_lg_cfg++; fclose(cf); }
        g_lg_learn = true;
    }
    if (g_lg_learn_dir || g_lg_model_path || g_lg_board_path) {
        printf("[lgbm] features v%d: %d, hash %016llx\n", LG_FEATURE_VERSION, LG_NF, (unsigned long long)g_lg_hash);
        if (g_lg_learn_dir)
        {
            printf("[lgbm] learn -> %s: rows %d..%d, children per row ", g_lg_learn_dir, g_lg_learn_lo, g_lg_learn_hi);
            lg_print_counts(stdout);
            printf(", %" PRIu64 " nodes each, %u dived boards each (%u dives, no polish)\n",
                   g_lg_learn_nodes, g_lg_learn_m, g_end_dive);
        }
        if (g_lg_model_path) {
            printf("[lgbm] model %s: %d term(s), rows %d..%d, score = %g x hand + %g x model",
                   g_lg_model_path, g_lg_node.b.n_terms, g_lg_model_lo, g_lg_model_hi,
                   g_lg_node.b.hand_coef, g_lg_W);
            if (g_lg_rerank_on) printf(", shortlist %g x width%s\n", g_lg_rerank, g_lg_temp > 0 ? " + Gumbel noise" : "");
            else printf(": off (--lambda_model 0)\n");
            const LgbBundle *b = &g_lg_node.b;
            for (int j = 0; j < b->n_terms; j++)
                printf("[lgbm]   term %d: %g x %s (%s, %d trees)\n", j, b->coef[j], b->path[j],
                       b->model[j].objective, b->model[j].n_trees);
            for (int r = 0; r < LGB_MAX_ROWS; r++) {
                if (!b->row_set[r] || !lg_in(r, g_lg_model_lo, g_lg_model_hi)) continue;
                if (!lgb_bundle_row_active(b, r)) { printf("[lgbm]   row %d: the hand score alone\n", r); continue; }
                printf("[lgbm]   row %d: %g x hand, terms", r, b->row_hand[r]);
                for (int j = 0; j < b->n_terms; j++) printf(" %g", b->row_coef[r][j]);
                printf("\n");
            }
        }
        if (g_lg_board_path)
            printf("[lgbm] board model %s: %d term(s), stop-row boards emitted best first, %g of them kept\n",
                   g_lg_board_path, g_lg_board.b.n_terms, g_lg_board_keep);
        fflush(stdout);
    }
}

static void lg_finish(void) {
    if (!(g_lg_learn_dir || g_lg_model_path || g_lg_board_path)) return;
    if (g_lg_learn_dir)
        printf("[sum] lgbm learn: %" PRIu64 " children labelled (%" PRIu64 " censored), %" PRIu64
               " nodes, %" PRIu64 " stop-row boards found, %" PRIu64 " teacher boards dived, %" PRIu64
               " board records; teacher %.1fs + dives %.1fs (the dive totals above include these dives)\n",
               g_lg_tot.children, g_lg_tot.censored, g_lg_tot.nodes, g_lg_tot.boards_found,
               g_lg_tot.teach_dived, g_lg_tot.logged_boards, g_lg_tot.t_teach, g_lg_tot.t_tdive);
    if (g_lg_rerank_on || g_lg_board.on) {
        const uint64_t n = g_lg_tot.reranked + g_lg_tot.triaged;
        printf("[sum] lgbm model: %" PRIu64 " children reranked over %" PRIu64 " rows, %" PRIu64
               " stop-row boards triaged (%" PRIu64 " kept); features %.2fs, predict %.2fs, sort %.2fs"
               " (%.2f us per child)\n",
               g_lg_tot.reranked, g_lg_tot.rerank_rows, g_lg_tot.triaged, g_lg_tot.triage_kept,
               g_lg_tot.t_feat, g_lg_tot.t_pred, g_lg_tot.t_sort,
               n ? 1e6 * (g_lg_tot.t_feat + g_lg_tot.t_pred + g_lg_tot.t_sort) / (double)n : 0.0);
    }
    if (g_lg_fn) { fclose(g_lg_fn); fclose(g_lg_fb); fclose(g_lg_frows); fclose(g_lg_fcfg); g_lg_fn = NULL; }
}
