/*
 * E555_reflow.c -- places as many pieces as possible on partial boards, with no
 * breaks, and turns one board into several different ones.
 *
 *   E555_reflow seed.txt boards.csv output.csv [options]
 *
 * It works in two ways. The FILL places pieces in and around the empty cells.
 * The TWIN search changes the core: a twin is the same partial board with a
 * group of whole columns or rows tiled by other pieces. Twins are filled too.
 *
 * INPUT. Any board CSV: the last 512 fields of a row are pos[256] and rot[256]
 * (999 = unplaced), the first field is the board's id, '#' and '%' lines are
 * comments. Meant for boards with one open region of some 40-60 cells. On a
 * board with breaks, the pieces that carry them are lifted first, those with
 * the most breaks first, until at most --breaks (default 0) are left.
 *
 * STEPS for each board (run_item). The fill has the first third of the time,
 * the twin search the second, filling the twins the rest; the last tenth is
 * kept for the check.
 *
 *   1. Fill, one of two:
 *      small windows (default, src_try). Lift 6-9 cells at an empty cell,
 *        search all refills with the lifted and the unplaced pieces, and keep
 *        one with the fewest empty cells, at random among equals. Now and then
 *        one empty cell more is accepted. Every state is a legal board without
 *        breaks. --halo layers of placed cells around the empty ones may move.
 *        --join_holes lets more cells stay empty when they share edges.
 *      sliding columns (--columns, slide_try). A window of --strip_width whole
 *        columns sweeps across the board. The ends of its columns are lifted
 *        and refilled by an exact search; the empty cells of a column stay
 *        together at its end. Each sweep draws its side from --sides, so the
 *        columns grow from every side named there.
 *      Both run in tries of a few seconds. Each try starts from the input
 *      board, all but the first with a random set of small swaps applied (1-3
 *      placed pieces that unplaced ones can replace; off with --no_swaps).
 *   2. Twins (find_twins). Every group of --twin_columns neighbouring columns is
 *      taken from the frame up to its first empty cells and tiled completely,
 *      with its own and the unplaced pieces. All four sides are done; seen from
 *      the left and right, a group is rows. Small groups are searched to the
 *      end, shortest first. Wide ones are sampled from random starts, those
 *      that gave most twins per second first. --core D keeps only twins that
 *      change a cell at least D steps from every empty cell.
 *   3. The board and its twins are filled in rounds; the better half goes on
 *      until one is left.
 *   4. Last check (group_pass). Every group of 1..--check_columns whole columns
 *      or rows of the best board is lifted, and all ways to place one more
 *      piece are searched. Off with --columns: it scatters the empty cells.
 *
 * HOLES. --holes frees the pieces of chosen cells (a 0/1 mask file, top:K,
 * left:K, box:..). Every other try starts with them in place, so a board never
 * ends with more empty cells than it had; the other tries and the twin search
 * start without them. Shorter columns and more unplaced pieces give more
 * twins: --holes top:6 --core 3 is a good start for a new core. --holes_only
 * keeps every other piece where it is.
 *
 * ORDER OF BOARDS. Fewest empty cells, then fewest breaks, then the highest
 * closing score: the score once every empty cell takes a leftover piece, chosen
 * together for the most matches (the best possible when no two empty cells
 * touch).
 *
 * OUTPUT. Up to --ties fills per board, at least --min_diff cells apart, and the
 * best fill of every twin; at least one row for every board searched, unless
 * --max_empty or --dedup_diff drops it. --top N also writes the best N of the
 * run, --twins_out the twins unfilled (the diver finishes those better).
 *
 * REPEATABILITY. Each board has its own random numbers, keyed by the board and
 * --rng_seed. With --nodes the work is counted, not timed, and the output does
 * not depend on --threads or on the machine.
 *
 * In the code a group of columns is a Block, a board or twin being filled a Src,
 * and a finished fill a Cand. PROJECT_E555.md 9.6 says what to use when.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <omp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../B_beam/E555_database.h"

#define NC           256                /* cells, and pieces */
#define NO_CELL      999
#define RF_FIELDS    1024
#define FL_W         16                 /* words of a piece-orientation set */
#define FL_WIN       16                 /* cells of a refill window, at most */
#define ANY          NUM_COLORS_TOTAL   /* a side with nothing to match */
#define NCOL         (NUM_COLORS_TOTAL + 1)

/* Tuning of the fill (measured). */
#define GR_MAX       64                 /* cells of a group of whole columns */
#define FL_CAP       20000              /* nodes of one window refill */
#define FL_TIES      4                  /* equal refills seen before choosing */
#define FL_NEAR      80                 /* % of windows laid on an empty cell */
#define FL_WORSE     0.01               /* chance to allow one empty cell more */
#define FL_BACK      3                  /* ... while within this many of the best */
#define FL_TRY_SEC   4.0                /* one try */
#define FL_BRK_COST  3                  /* --breaks: an empty cell costs 3 breaks */
#define JN_TIES      2                  /* --join_holes: equal refills seen, */
#define JN_WORSE     0.02               /* chance to allow a worse one, */
#define JN_SLACK     133                /* by at most so many hundredths of a cell */
#define SL_MAX_W     8                  /* --columns: columns of a window, at most */
#define SL_CAP       2000               /* nodes of one window */
#define SL_TIES      4
#define SL_DEPTH     5                  /* most windows free at most so many pieces a */
#define SL_FULL      0.1                /* column, this share of them all */
#define SL_TRY_SEC   2.0
#ifndef RF_FILL_SHARE
#define RF_FILL_SHARE (1.0 / 3)       /* of a board's time: fills first, */
#define RF_BLOCK_SHARE (2.0 / 3)      /* the blocks up to here, the race, */
#define RF_CHECK_SHARE 0.1            /* and the last check of whole columns */
#endif
#define RF_MIN_OPEN  30                 /* smaller regions grow by whole layers */
#define RF_DRY       10000000           /* wide blocks: nodes without a twin before a */
#define RF_BURST     16                 /* new start, and twins from one start */
#define RF_DEEP      5                  /* they change a cell this far from the empty ones */
#define RF_MAX_SWAPS 512
#define RF_MAX_BLOCKS 640              /* 4 sides, widths 1..16: 544 */
#define RF_WORK_SEC  5e7                /* --nodes: work counted as one second */
#define RF_WORK_GROUP 5
#define RF_WORK_FILL 20                 /* ... of one fill node (a block's: 1) */
#define RF_WORK_SLIDE 3                 /* ... of a sliding window's */

/* -- Options ---------------------------------------------------------------- */
static double   o_time      = 30.0;     /* --time_limit S */
static bool     o_time_auto = false;
static uint64_t o_nodes     = 0;        /* --nodes N: work instead of time */
static double   o_wall      = 0.0;
static int      o_ties      = 4;
static int      o_min_diff  = 4;
static int      o_max_empty = -1;
static int      o_top       = 0;
static bool     o_twins     = true;
static const char *o_twins_out = NULL;
static int      o_widths[16] = { 4, 5, 6, 7, 8, 9, 10, 11, 12 }, o_nwidths = 9;
static char     o_sides[8]  = "";       /* "" = auto */
static int      o_check     = -1;       /* --check_columns N; -1 = 3, or 0 with --columns */
static int      o_core      = 1;
static int      o_max_twins = 0;        /* 0 = auto */
static int      o_halo      = 2;
static int      o_join      = 0;        /* --join_holes, in hundredths of a cell */
static bool     o_slide     = false;    /* --columns */
static int      o_starts[64], o_nstarts = 0;    /* its list; none = every column */
static int      o_strip[SL_MAX_W] = { 2, 3, 4 }, o_nstrip = 3;
static bool     o_swaps     = true;
static bool     o_hole[NC];             /* --holes: the cells to free */
static const char *o_holes[8];          /* its arguments, one per use */
static int      o_nholes    = 0;
static bool     o_holes_only = false;
static int      o_breaks    = 0;
static int      o_dedup     = 2;        /* -1 = no duplicate removal at all */
static int      o_copies    = 0;        /* 0 = auto */
static uint64_t o_seed      = 1;
static uint64_t o_start     = 0, o_num = 0;

static volatile sig_atomic_t g_stop = 0;
static void handle_stop(int sig) { g_stop = 1; signal(sig, SIG_DFL); }
static double g_t0, g_deadline = 0.0;
static inline bool halted(void) {
    return g_stop || (g_deadline > 0.0 && omp_get_wtime() >= g_deadline);
}

/* -- Pieces, boards --------------------------------------------------------- */

/* An oriented piece is o = piece * 4 + rot; side d (0 top, 1 right, 2 bottom,
   3 left) of it is g_side[o][d]. A board is int16_t[256], one o per cell, -1
   where it is empty. */
static uint8_t g_side[NC * 4][4];
static const int DR[4] = { 1, 0, -1, 0 }, DC[4] = { 0, 1, 0, -1 };

static inline int cell_at(int x, int d) {       /* the neighbour, -1 = the frame */
    const int r = x / PUZZLE_SIDE + DR[d], c = x % PUZZLE_SIDE + DC[d];
    return r < 0 || c < 0 || r >= PUZZLE_SIDE || c >= PUZZLE_SIDE ? -1 : r * PUZZLE_SIDE + c;
}

static inline uint32_t below(RNG *r, uint32_t n) {
    return (uint32_t)(((rng_next(r) >> 32) * (uint64_t)n) >> 32);
}

static void build_sides(void) {
    for (int p = 0; p < NC; p++) {
        const int e[4] = { g_seed_top[p], g_seed_right[p], g_seed_bottom[p], g_seed_left[p] };
        for (int s = 0; s < 4; s++)
            for (int d = 0; d < 4; d++) g_side[p * 4 + s][d] = (uint8_t)e[(d + s) & 3];
    }
}

/* The frame colour faces exactly the frame. */
static inline bool seats(int o, int x) {
    for (int d = 0; d < 4; d++) if ((g_side[o][d] == 0) != (cell_at(x, d) < 0)) return false;
    return true;
}

/* A quarter-turn counter-clockwise: the left side becomes the bottom. */
static void turn(const int16_t *a, int16_t *b) {
    for (int x = 0; x < NC; x++) {
        const int r = x / PUZZLE_SIDE, c = x % PUZZLE_SIDE;
        const int o = a[x];
        b[c * PUZZLE_SIDE + PUZZLE_SIDE - 1 - r] = (int16_t)(o < 0 ? -1 : (o & ~3) | ((o + 1) & 3));
    }
}
static void turns(const int16_t *a, int k, int16_t *b) {
    int16_t t[NC];
    memcpy(b, a, sizeof t);
    for (; k > 0; k--) { memcpy(t, b, sizeof t); turn(t, b); }
}
static inline int side_turns(char c) { return c == 'b' ? 0 : c == 'l' ? 1 : c == 't' ? 2 : 3; }
static int cell_back(int x, int k) {            /* turned cell -> the input's */
    for (; k > 0; k--) {
        const int r = x / PUZZLE_SIDE, c = x % PUZZLE_SIDE;
        x = (PUZZLE_SIDE - 1 - c) * PUZZLE_SIDE + r;
    }
    return x;
}

typedef struct { int empty, score, breaks; } Count;

static Count count_board(const int16_t *g) {
    Count k = { 0, 0, 0 };
    for (int x = 0; x < NC; x++) {
        if (g[x] < 0) { k.empty++; continue; }
        for (int d = 0; d < 2; d++) {
            const int y = cell_at(x, d);
            if (y < 0 || g[y] < 0) continue;
            if (g_side[g[x]][d] == g_side[g[y]][d ^ 2]) k.score++; else k.breaks++;
        }
    }
    return k;
}

/* Every piece once, seated legally, at most `breaks` breaks. */
static bool board_ok(const int16_t *g, int breaks, char *why, size_t n) {
    bool seen[NC] = { false };
    for (int x = 0; x < NC; x++) {
        if (g[x] < 0) continue;
        const int p = g[x] >> 2;
        if (seen[p]) { snprintf(why, n, "piece %d is on the board twice", p); return false; }
        seen[p] = true;
        if (!seats(g[x], x)) {
            snprintf(why, n, "piece %d does not fit cell (%d,%d)", p, x / PUZZLE_SIDE, x % PUZZLE_SIDE);
            return false;
        }
    }
    const Count k = count_board(g);
    if (k.breaks > breaks) { snprintf(why, n, "%d breaks", k.breaks); return false; }
    return true;
}

static uint64_t board_hash(const int16_t *g, uint64_t salt) {
    uint64_t h = salt;
    for (int x = 0; x < NC; x++)
        if (g[x] >= 0) h ^= splitmix64(salt + ((uint64_t)x << 10 | (uint64_t)g[x]));
    return h;
}

/* One orientation for all four turns of a board: its smallest corner piece at
   the bottom left. Without a corner piece: the smallest hash. */
static void canonical(const int16_t *g, int16_t *out) {
    static const int corner[4] = { 0, 15, 255, 240 };   /* bottom of 0, 3, 2, 1 turns.. */
    int best = -1, at = 0;
    for (int k = 0; k < 4; k++) {
        const int o = g[corner[k]];
        if (o >= 0 && (best < 0 || (o >> 2) < best)) { best = o >> 2; at = k; }
    }
    if (best >= 0) {                    /* turn until that corner is at cell 0 */
        turns(g, (4 - at) & 3, out);
        return;
    }
    uint64_t lo = 0;
    int16_t t[NC];
    for (int k = 0; k < 4; k++) {
        turns(g, k, t);
        const uint64_t h = board_hash(t, 1);
        if (!k || h < lo) { lo = h; memcpy(out, t, sizeof t); }
    }
}

/* -- Closing score ---------------------------------------------------------- */

#define CL_MAX 40

static int sides_met(const int16_t *g, int x) {
    int n = 0;
    for (int d = 0; d < 4; d++) {
        const int y = cell_at(x, d);
        n += y >= 0 && g[y] >= 0 && g_side[g[x]][d] == g_side[g[y]][d ^ 2];
    }
    return n;
}

/* Two empty cells that touch were filled without looking at each other: swaps
   and turns of the pieces put there, while they gain. */
static void close_touching(int16_t *b, const int *hole, int nh, const bool *touch) {
    bool more = true;
    for (int pass = 0; pass < 4 && more; pass++) {
        more = false;
        for (int i = 0; i < nh; i++) {
            if (!touch[i]) continue;
            for (int j = 0; j < nh; j++) {
                const int x = hole[i], y = hole[j], ox = b[x], oy = b[y];
                int bx = ox, by = oy, top = sides_met(b, x) + (i == j ? 0 : sides_met(b, y));
                const int top0 = top;
                for (int t = 0; t < (i == j ? 4 : 16); t++) {
                    const int nx = (i == j ? ox : oy) / 4 * 4 + (t & 3), ny = ox / 4 * 4 + (t >> 2);
                    if (!seats(nx, x) || (i != j && !seats(ny, y))) continue;
                    b[x] = (int16_t)nx; if (i != j) b[y] = (int16_t)ny;
                    const int v = sides_met(b, x) + (i == j ? 0 : sides_met(b, y));
                    if (v > top) { top = v; bx = nx; by = ny; }
                }
                b[x] = (int16_t)bx; if (i != j) b[y] = (int16_t)by;
                more |= top > top0;
            }
        }
    }
}

/* The score of the full board once every empty cell takes a leftover piece, one
   each, chosen together for the most matches with the pieces placed now: the
   best possible when no two empty cells touch, else reachable but perhaps not
   the best. -1 with more than CL_MAX empty cells. */
static int closing_score(const int16_t *g, int score) {
    int hole[CL_MAX], nh = 0, left[CL_MAX], nl = 0, joints = 0;
    bool touch[CL_MAX] = { false };
    uint8_t turn4[CL_MAX][CL_MAX];
    bool on[NC] = { false };
    for (int x = 0; x < NC; x++) {
        if (g[x] >= 0) { on[g[x] >> 2] = true; continue; }
        if (nh == CL_MAX) return -1;
        for (int d = 0; d < 4; d++) { const int y = cell_at(x, d); touch[nh] |= y >= 0 && g[y] < 0; }
        joints += touch[nh];
        hole[nh++] = x;
    }
    for (int p = 0; p < NC; p++) if (!on[p]) left[nl++] = p;
    int cost[CL_MAX + 1][CL_MAX + 1];           /* unmatched sides; 100 = no seat */
    for (int i = 0; i < nh; i++) {
        int want[4];
        for (int d = 0; d < 4; d++) {
            const int y = cell_at(hole[i], d);
            want[d] = y < 0 ? 0 : g[y] < 0 ? -1 : g_side[g[y]][d ^ 2];
        }
        for (int j = 0; j < nl; j++) {
            int best = 100;
            turn4[i][j] = 0;
            for (int s = 0; s < 4; s++) {
                const uint8_t *e = g_side[left[j] * 4 + s];
                int m = 0;
                for (int d = 0; d < 4 && m < 100; d++) {
                    if ((want[d] == 0) != (e[d] == 0)) m = 100;
                    else m += want[d] > 0 && e[d] != want[d];
                }
                if (m < best) { best = m; turn4[i][j] = (uint8_t)s; }
            }
            cost[i + 1][j + 1] = best;
        }
    }
    int sides = 0;                              /* joints of the holes with pieces */
    for (int i = 0; i < nh; i++)
        for (int d = 0; d < 4; d++) { const int y = cell_at(hole[i], d); sides += y >= 0 && g[y] >= 0; }
    /* Hungarian method, O(n^3). */
    int u[CL_MAX + 1] = { 0 }, v[CL_MAX + 1] = { 0 }, p[CL_MAX + 1] = { 0 }, way[CL_MAX + 1] = { 0 };
    for (int i = 1; i <= nh; i++) {
        int minv[CL_MAX + 1], j0 = 0;
        bool used[CL_MAX + 1] = { false };
        for (int j = 0; j <= nh; j++) minv[j] = INT_MAX;
        p[0] = i;
        do {
            used[j0] = true;
            int delta = INT_MAX, j1 = 0;
            for (int j = 1; j <= nh; j++) {
                if (used[j]) continue;
                const int c = cost[p[j0]][j] - u[p[j0]] - v[j];
                if (c < minv[j]) { minv[j] = c; way[j] = j0; }
                if (minv[j] < delta) { delta = minv[j]; j1 = j; }
            }
            for (int j = 0; j <= nh; j++)
                if (used[j]) { u[p[j]] += delta; v[j] -= delta; } else minv[j] -= delta;
            j0 = j1;
        } while (p[j0]);
        do { const int j1 = way[j0]; p[j0] = p[j1]; j0 = j1; } while (j0);
    }
    int miss = 0;
    for (int j = 1; j <= nh; j++) if (nh) { const int c = cost[p[j]][j]; miss += c > 4 ? 4 : c; }
    if (!joints) return score + sides - miss;
    int16_t b[NC];
    memcpy(b, g, sizeof b);
    for (int j = 1; j <= nh; j++)
        b[hole[p[j] - 1]] = (int16_t)(left[j - 1] * 4 + turn4[p[j] - 1][j - 1]);
    close_touching(b, hole, nh, touch);
    return count_board(b).score;
}

/* -- Candidates: the best different boards of one source --------------------- */

typedef struct { int16_t g[NC]; int empty, breaks, score, close; } Cand;
typedef struct { Cand *c; int n, cap; } CandList;

static inline int64_t cand_key(int empty, int breaks, int close) {
    return (int64_t)empty * 1000000 + breaks * 1000 - close;
}
/* Empty cells, in hundredths under --join_holes: there every joint two of them
   share, or one has on the frame, counts o_join less. (Of a cell's 4 sides the
   others are loose joints, counted once.) */
static inline int cost_of(int empty, int loose) {
    return o_join ? (100 - 4 * o_join) * empty + o_join * loose : empty;
}
#define ALL_JOINTS (2 * PUZZLE_SIDE * (PUZZLE_SIDE - 1))
static inline int64_t key_part(const Cand *c, int close) {      /* a placed joint is not loose */
    return cand_key(cost_of(c->empty, ALL_JOINTS - c->score - c->breaks), c->breaks, close);
}
static inline int64_t key_of(const Cand *c) { return key_part(c, c->close); }

static int cells_apart(const int16_t *a, const int16_t *b, int most) {
    int n = 0;
    for (int x = 0; x < NC && n <= most; x++) n += a[x] != b[x];
    return n;
}

/* Keeps the list sorted, at most cap long, any two boards at least
   --min_diff cells apart: a new board replaces every worse one near it. */
static void cand_add(CandList *l, const Cand *c) {
    const int64_t k = key_of(c);
    if (l->n == l->cap && k >= key_of(&l->c[l->n - 1])) return;
    for (int i = 0; i < l->n && key_of(&l->c[i]) <= k; i++)
        if (cells_apart(l->c[i].g, c->g, o_min_diff) < o_min_diff) return;
    int m = 0;
    for (int i = 0; i < l->n; i++) {
        if (key_of(&l->c[i]) > k && cells_apart(l->c[i].g, c->g, o_min_diff) < o_min_diff) continue;
        if (m != i) l->c[m] = l->c[i];
        m++;
    }
    l->n = m;
    if (l->n == l->cap) l->n--;
    int at = l->n;
    while (at > 0 && key_of(&l->c[at - 1]) > k) { l->c[at] = l->c[at - 1]; at--; }
    l->c[at] = *c;
    l->n++;
}

static void cand_make(Cand *c, const int16_t *g) {
    memcpy(c->g, g, sizeof c->g);
    const Count k = count_board(g);
    c->empty = k.empty; c->breaks = k.breaks; c->score = k.score;
    c->close = closing_score(g, k.score);
}

/* The groups of touching empty cells, and the joints inside them. */
static int hole_groups(const int16_t *g, int *joined) {
    bool seen[NC] = { false };
    int n = 0, queue[NC];
    *joined = 0;
    for (int x = 0; x < NC; x++) {
        if (g[x] >= 0 || seen[x]) continue;
        int head = 0, tail = 0;
        queue[tail++] = x; seen[x] = true; n++;
        while (head < tail) {
            const int y = queue[head++];
            for (int d = 0; d < 4; d++) {
                const int z = cell_at(y, d);
                if (z < 0 || g[z] >= 0) continue;
                *joined += d < 2;
                if (!seen[z]) { seen[z] = true; queue[tail++] = z; }
            }
        }
    }
    return n;
}

/* -- Clues ------------------------------------------------------------------ */

typedef struct { int n; int cell[CLUE_N], o[CLUE_N]; } Clues;

static inline bool clue_on(int k) { return k == 0 ? g_clue_mask & CLUE_CENTER : (g_clue_mask & CLUE_CORNERS) != 0; }

static void clues_of(int orient, Clues *q) {
    q->n = 0;
    if (orient < 0) return;
    for (int k = 0; k < CLUE_N; k++) {
        if (!clue_on(k)) continue;
        const ClueCell *cc = &g_clue[orient][k];
        q->cell[q->n] = cc->row * PUZZLE_SIDE + cc->col;
        q->o[q->n++] = cc->piece * 4 + cc->spin;
    }
}
static inline int clue_cell(const Clues *q, int x) {
    for (int k = 0; k < q->n; k++) if (q->cell[k] == x) return q->o[k];
    return -1;
}
static inline bool clue_piece(const Clues *q, int p) {
    for (int k = 0; k < q->n; k++) if (q->o[k] >> 2 == p) return true;
    return false;
}

/* -- Clock: seconds, or counted work under --nodes ---------------------------- */

typedef struct { double t0; uint64_t work; } Clk;
static inline double clk(const Clk *c) {
    return o_nodes ? (double)c->work / RF_WORK_SEC : omp_get_wtime() - c->t0;
}

/* -- Fill: window refills over an open region -------------------------------- */

/* The region's cells and the pieces that may go there, renumbered from 0; an
   oriented piece is k * 4 + rot, a set of them FL_W words. Inner pieces come
   first, so an inner cell reads only the words lo..hi-1. */
typedef struct {
    int      n, np;                             /* cells, pieces */
    uint8_t  cell[NC], lo[NC], hi[NC];
    int16_t  idx[NC], nb[NC][4];                /* neighbour in the region or -1 */
    uint16_t pc[NC];
    int8_t   out[NC][4];                        /* colour a fixed neighbour shows, or -1 */
    uint8_t  col[NC * 4][4];
    uint64_t fit[4][NUM_COLORS_TOTAL][FL_W];    /* side d shows colour c */
    uint64_t seat[NC][FL_W];                    /* fits the frame (and the clue) */
    uint64_t base[NC][FL_W];                    /* ... and the fixed neighbours */
} Prob;

typedef struct {
    Prob     P;
    int16_t  st[NC];
    uint64_t av[FL_W];                          /* unused pieces */
    int      empty, brk, fixed_brk;             /* brk: breaks touching the region */
    int      loose;                             /* --join_holes: joints with an empty side */
    uint64_t hash;
    RNG      r;
    /* the window being refilled */
    int      m, best, ties, room;               /* room: breaks it may use */
    uint8_t  w[FL_WIN];
    int8_t   pos[NC];
    int16_t  cur[FL_WIN], bs[FL_WIN];
    uint64_t nodes, total;
    bool     stop;
} Walk;

static void prob_build(Prob *P, const int16_t *g, const bool *open, const Clues *q) {
    memset(P, 0, sizeof *P);
    bool fixed[NC] = { false };
    for (int x = 0; x < NC; x++) if (g[x] >= 0 && !open[x]) fixed[g[x] >> 2] = true;
    int np = 0, ni = 0;
    for (int z = 0; z < 3; z++) {
        for (int p = 0; p < NC; p++) {
            const uint8_t *e = g_side[p * 4];
            if (!fixed[p] && (!e[0]) + (!e[1]) + (!e[2]) + (!e[3]) == z) P->pc[np++] = (uint16_t)p;
        }
        if (!z) ni = np;
    }
    for (int x = 0; x < NC; x++) {
        P->idx[x] = -1;
        if (open[x]) { P->idx[x] = (int16_t)P->n; P->cell[P->n++] = (uint8_t)x; }
    }
    P->np = np;
    const int nw = (np * 4 + 63) / 64;
    for (int o = 0; o < np * 4; o++)
        for (int d = 0; d < 4; d++) {
            const int c = g_side[P->pc[o >> 2] * 4 + (o & 3)][d];
            P->col[o][d] = (uint8_t)c;
            P->fit[d][c][o >> 6] |= 1ULL << (o & 63);
        }
    for (int i = 0; i < P->n; i++) {
        const int x = P->cell[i], need = clue_cell(q, x);
        bool rim = false;
        for (int o = 0; o < np * 4; o++) {
            const int go = P->pc[o >> 2] * 4 + (o & 3);
            if (seats(go, x) && (need >= 0 ? go == need : !clue_piece(q, go >> 2)))
                P->seat[i][o >> 6] |= 1ULL << (o & 63);
        }
        memcpy(P->base[i], P->seat[i], sizeof P->base[i]);
        for (int d = 0; d < 4; d++) {
            const int y = cell_at(x, d);
            P->nb[i][d] = -1; P->out[i][d] = -1;
            if (y < 0) { rim = true; continue; }
            if (open[y]) { P->nb[i][d] = P->idx[y]; continue; }
            if (g[y] < 0) continue;
            const int c = g_side[g[y]][d ^ 2];
            P->out[i][d] = (int8_t)c;
            for (int w = 0; w < nw; w++) P->base[i][w] &= P->fit[d][c][w];
        }
        P->lo[i] = rim ? (uint8_t)(ni * 4 / 64) : 0;
        P->hi[i] = rim ? (uint8_t)nw : (uint8_t)((ni * 4 + 63) / 64);
        if (P->hi[i] <= P->lo[i]) P->hi[i] = P->lo[i] + 1;
    }
}

static inline uint64_t z_hash(int i, int o) { return splitmix64((uint64_t)i << 10 | (uint64_t)o); }
static inline void take(Walk *w, int o) { w->av[o >> 6] &= ~(15ULL << (o & 60)); }
static inline void give(Walk *w, int o) { w->av[o >> 6] |=   15ULL << (o & 60);  }

/* Breaks of orientation o on region cell i against what is placed. */
static int mismatches(const Walk *w, int i, int o) {
    const Prob *P = &w->P;
    int m = 0;
    for (int d = 0; d < 4; d++) {
        const int j = P->nb[i][d];
        const int c = j >= 0 ? (w->st[j] >= 0 ? P->col[w->st[j]][d ^ 2] : -1) : P->out[i][d];
        m += c >= 0 && c != P->col[o][d];
    }
    return m;
}

static void walk_init(Walk *w, const int16_t *g, const bool *open, const Clues *q, RNG r) {
    prob_build(&w->P, g, open, q);
    const Prob *P = &w->P;
    memset(w->av, 0, sizeof w->av);
    for (int k = 0; k < P->np; k++) give(w, k * 4);
    memset(w->st, -1, sizeof w->st);
    memset(w->pos, -1, sizeof w->pos);
    w->r = r; w->empty = P->n; w->brk = 0; w->hash = 0; w->total = 0;
    int16_t loc[NC];
    memset(loc, -1, sizeof loc);
    for (int k = 0; k < P->np; k++) loc[P->pc[k]] = (int16_t)k;
    for (int i = 0; i < P->n; i++) {
        const int o = g[P->cell[i]];
        if (o < 0) continue;
        const int l = loc[o >> 2] * 4 + (o & 3);
        w->brk += mismatches(w, i, l);
        w->st[i] = (int16_t)l; take(w, l); w->empty--; w->hash ^= z_hash(i, l);
    }
    int16_t f[NC];
    for (int x = 0; x < NC; x++) f[x] = open[x] ? -1 : g[x];
    w->fixed_brk = count_board(f).breaks;
    w->loose = 0;
    for (int i = 0; i < P->n && o_join; i++)
        for (int d = 0; d < 4 && w->st[i] < 0; d++) {
            const int j = P->nb[i][d];
            w->loose += cell_at(P->cell[i], d) >= 0 && !(j >= 0 && j < i && w->st[j] < 0);
        }
}

static void walk_board(const Walk *w, const int16_t *g, const bool *open, int16_t *out) {
    memcpy(out, g, NC * sizeof *out);
    for (int i = 0; i < w->P.n; i++) {
        const int x = w->P.cell[i], o = w->st[i];
        if (open[x]) out[x] = (int16_t)(o < 0 ? -1 : w->P.pc[o >> 2] * 4 + (o & 3));
    }
}

static inline bool domain(const Walk *w, int i, uint64_t *D) {
    const Prob *P = &w->P;
    const uint64_t *f[4];
    int nf = 0;
    for (int d = 0; d < 4; d++) {
        const int j = P->nb[i][d];
        if (j >= 0 && w->st[j] >= 0) f[nf++] = P->fit[d][P->col[w->st[j]][d ^ 2]];
    }
    uint64_t any = 0;
    for (int k = P->lo[i]; k < P->hi[i]; k++) {
        uint64_t x = P->base[i][k] & w->av[k];
        for (int q = 0; q < nf; q++) x &= f[q][k];
        D[k] = x; any |= x;
    }
    return any != 0;
}

/* A finished refill: better than all before, or one of the equals, each kept
   with the same chance. */
static void refill_leaf(Walk *w, int cost) {
    if (cost < w->best) { w->best = cost; w->ties = 0; }
    w->ties++;
    if (below(&w->r, (uint32_t)w->ties) == 0) memcpy(w->bs, w->cur, sizeof w->bs);
    if (w->ties >= (o_join ? JN_TIES : FL_TIES)) w->stop = true;
}

/* The window's cells in order, pieces in random order, an empty cell last.
   dead: cells left with no piece that fits, already counted as empty. */
static void refill_dfs(Walk *w, int k, int empty, uint32_t dead) {
    while (k < w->m && (dead >> k & 1)) w->cur[k++] = -1;
    if (k == w->m) { refill_leaf(w, empty); return; }
    if (++w->nodes > FL_CAP) { w->stop = true; return; }
    const Prob *P = &w->P;
    const int i = w->w[k], lo = P->lo[i], span = P->hi[i] - lo;
    uint64_t D[FL_W];
    domain(w, i, D);
    const int w0 = (int)below(&w->r, (uint32_t)span), b0 = (int)below(&w->r, 64);
    for (int q = 0; q <= span && !w->stop; q++) {       /* from a random bit, around */
        const int word = lo + (w0 + q) % span;
        uint64_t x = D[word];
        if (q == 0) x &= ~0ULL << b0; else if (q == span) x &= ~(~0ULL << b0);
        for (; x && !w->stop; x &= x - 1) {
            const int o = word * 64 + __builtin_ctzll(x);
            w->st[i] = w->cur[k] = (int16_t)o;
            take(w, o);
            uint32_t dd = dead;
            int e = empty;
            for (int d = 0; d < 4; d++) {
                const int j = P->nb[i][d];
                if (j < 0 || w->pos[j] <= k || (dd >> w->pos[j] & 1)) continue;
                uint64_t T[FL_W];
                if (!domain(w, j, T)) { dd |= 1u << w->pos[j]; e++; }
            }
            if (e <= w->best) refill_dfs(w, k + 1, e, dd);
            give(w, o);
            w->st[i] = -1;
        }
    }
    if (!w->stop && empty + 1 <= w->best) {
        w->cur[k] = -1;
        refill_dfs(w, k + 1, empty + 1, dead);
    }
}

/* --join_holes: the joints that window cell k makes loose, given the window's
   cells before it. */
static int loosened(const Walk *w, int k, bool hole) {
    const int i = w->w[k];
    int n = 0;
    for (int d = 0; d < 4; d++) {
        const int j = w->P.nb[i][d];
        if (j < 0)              n += hole && w->P.out[i][d] >= 0;
        else if (w->pos[j] < 0) n += hole && w->st[j] >= 0;
        else if (w->pos[j] < k) n += hole || w->cur[w->pos[j]] < 0;
    }
    return n;
}

/* The same search for the smallest cost_of. A cell of `dead` has paid for being
   empty, not yet for its joints. above: the most that the cells left can still
   gain (an empty cell with 3 or 4 empty neighbours may cost less than nothing). */
static void refill_dfs_join(Walk *w, int k, int cost, uint32_t dead) {
    const int hole = 100 - 4 * o_join;
    if (k == w->m) { if (cost <= w->best) refill_leaf(w, cost); return; }
    const int above = hole < 0 ? -hole * (w->m - k - 1) : 0;
    const Prob *P = &w->P;
    const int i = w->w[k], lo = P->lo[i], span = P->hi[i] - lo;
    const int empty = cost + o_join * loosened(w, k, true) + (dead >> k & 1 ? 0 : hole);
    if (!(dead >> k & 1)) {
        if (++w->nodes > FL_CAP) { w->stop = true; return; }
        const int full = cost + o_join * loosened(w, k, false);
        uint64_t D[FL_W];
        if (full <= w->best + above) domain(w, i, D); else memset(D, 0, sizeof D);
        const int w0 = (int)below(&w->r, (uint32_t)span), b0 = (int)below(&w->r, 64);
        for (int q = 0; q <= span && !w->stop; q++) {
            const int word = lo + (w0 + q) % span;
            uint64_t x = D[word];
            if (q == 0) x &= ~0ULL << b0; else if (q == span) x &= ~(~0ULL << b0);
            for (; x && !w->stop; x &= x - 1) {
                const int o = word * 64 + __builtin_ctzll(x);
                w->st[i] = w->cur[k] = (int16_t)o;
                take(w, o);
                uint32_t dd = dead;
                int e = full;
                for (int d = 0; d < 4; d++) {
                    const int j = P->nb[i][d];
                    if (j < 0 || w->pos[j] <= k || (dd >> w->pos[j] & 1)) continue;
                    uint64_t T[FL_W];
                    if (!domain(w, j, T)) { dd |= 1u << w->pos[j]; e += hole; }
                }
                if (e <= w->best + above) refill_dfs_join(w, k + 1, e, dd);
                give(w, o);
                w->st[i] = -1;
            }
        }
    }
    if (!w->stop && empty <= w->best + above) {
        w->cur[k] = -1;
        refill_dfs_join(w, k + 1, empty, dead);
    }
}

static int window_loose(const Walk *w) {        /* joints of w->cur with an empty side */
    int n = 0;
    for (int k = 0; k < w->m; k++) n += loosened(w, k, w->cur[k] < 0);
    return n;
}

/* The same with breaks: pieces in order of their mismatches, the cost
   FL_BRK_COST per empty cell plus one per break, at most room breaks. */
static void refill_dfs_brk(Walk *w, int k, int empty, int brk) {
    const int cost = empty * FL_BRK_COST + brk;
    if (cost > w->best) return;
    if (k == w->m) { refill_leaf(w, cost); return; }
    if (++w->nodes > FL_CAP) { w->stop = true; return; }
    const Prob *P = &w->P;
    const int i = w->w[k], lo = P->lo[i], span = P->hi[i] - lo;
    uint64_t A[5][FL_W];                        /* by number of mismatches */
    const uint64_t *f[4];
    int nf = 0;
    for (int d = 0; d < 4; d++) {
        const int j = P->nb[i][d];
        const int c = j >= 0 ? (w->st[j] >= 0 ? P->col[w->st[j]][d ^ 2] : -1) : P->out[i][d];
        if (c >= 0) f[nf++] = P->fit[d][c];
    }
    for (int x = lo; x < lo + span; x++) {
        uint64_t a[5] = { P->seat[i][x] & w->av[x], 0, 0, 0, 0 };
        for (int q = 0; q < nf; q++) {
            for (int z = q + 1; z > 0; z--) a[z] = (a[z] & f[q][x]) | (a[z - 1] & ~f[q][x]);
            a[0] &= f[q][x];
        }
        for (int z = 0; z <= 4; z++) A[z][x] = a[z];
    }
    const int w0 = (int)below(&w->r, (uint32_t)span), b0 = (int)below(&w->r, 64);
    for (int z = 0; z <= nf && !w->stop; z++) {
        if (brk + z > w->room || cost + z > w->best) break;
        for (int q = 0; q <= span && !w->stop; q++) {
            const int word = lo + (w0 + q) % span;
            uint64_t x = A[z][word];
            if (q == 0) x &= ~0ULL << b0; else if (q == span) x &= ~(~0ULL << b0);
            for (; x && !w->stop; x &= x - 1) {
                const int o = word * 64 + __builtin_ctzll(x);
                w->st[i] = w->cur[k] = (int16_t)o;
                take(w, o);
                refill_dfs_brk(w, k + 1, empty, brk + z);
                give(w, o);
                w->st[i] = -1;
            }
        }
    }
    if (!w->stop) {
        w->cur[k] = -1;
        refill_dfs_brk(w, k + 1, empty + 1, brk);
    }
}

/* Lifts the hh x ww window at (r, c) and puts back the best refill found;
   slack: how much more it may cost than before. True if it moved. */
static bool refill(Walk *w, int r, int c, int hh, int ww, int slack) {
    const Prob *P = &w->P;
    const uint32_t ord = below(&w->r, 4);
    const int na = ord & 1 ? ww : hh, nb = ord & 1 ? hh : ww;
    int m = 0;
    for (int a = 0; a < na; a++)
        for (int b = 0; b < nb; b++) {
            int y = r + (ord & 1 ? b : a), x = c + (ord & 1 ? a : b);
            if (ord & 2) { y = 2 * r + hh - 1 - y; x = 2 * c + ww - 1 - x; }
            if (y < 0 || x < 0 || y >= PUZZLE_SIDE || x >= PUZZLE_SIDE) continue;
            const int i = P->idx[y * PUZZLE_SIDE + x];
            if (i < 0) continue;
            w->pos[i] = (int8_t)m;
            w->w[m++] = (uint8_t)i;
        }
    if (!m) return false;
    int16_t old[FL_WIN];
    int empty0 = 0, brk0 = 0, loose0 = 0;
    w->m = m;
    if (o_join) {
        for (int k = 0; k < m; k++) w->cur[k] = w->st[w->w[k]];
        loose0 = window_loose(w);
    }
    for (int k = 0; k < m; k++) {
        const int i = w->w[k];
        old[k] = w->st[i];
        if (old[k] < 0) { empty0++; continue; }
        if (o_breaks) brk0 += mismatches(w, i, old[k]);
        give(w, old[k]);
        w->st[i] = -1;
    }
    w->ties = 0; w->nodes = 0; w->stop = false;
    if (o_breaks) {
        w->best = empty0 * FL_BRK_COST + brk0 + slack;
        w->room = o_breaks - w->fixed_brk - (w->brk - brk0);
        refill_dfs_brk(w, 0, 0, 0);
    } else {
        uint32_t dead = 0;
        int e = 0;
        uint64_t T[FL_W];
        for (int k = 0; k < m; k++) if (!domain(w, w->w[k], T)) { dead |= 1u << k; e++; }
        if (o_join) {
            w->best = cost_of(empty0, loose0) + slack;
            refill_dfs_join(w, 0, cost_of(e, 0), dead);
        } else {
            w->best = empty0 + slack;
            if (e <= w->best) refill_dfs(w, 0, e, dead);
        }
    }
    w->total += w->nodes + 1;
    const int16_t *u = w->ties ? w->bs : old;
    if (o_join) {
        memcpy(w->cur, u, (size_t)m * sizeof *u);
        w->loose += window_loose(w) - loose0;
    }
    int empty1 = 0, brk1 = 0;
    bool moved = false;
    for (int k = 0; k < m; k++) {
        const int i = w->w[k];
        if (u[k] != old[k]) {
            moved = true;
            if (old[k] >= 0) w->hash ^= z_hash(i, old[k]);
            if (u[k] >= 0) w->hash ^= z_hash(i, u[k]);
        }
        w->pos[i] = -1;
        if (u[k] < 0) { empty1++; continue; }
        if (o_breaks) brk1 += mismatches(w, i, u[k]);
        w->st[i] = u[k];
        take(w, u[k]);
    }
    w->empty += empty1 - empty0;
    w->brk += brk1 - brk0;
    return moved;
}

static inline int walk_cost(const Walk *w) {
    return o_breaks ? w->empty * FL_BRK_COST + w->brk : cost_of(w->empty, w->loose);
}

/* One window: on a random empty cell mostly, else anywhere in the region. With
   nothing empty (--breaks), on a cell with a break. */
static bool walk_step(Walk *w, int best_cost) {
    static const int8_t shape[5][2] = { {2,3}, {3,2}, {3,3}, {2,4}, {4,2} };
    const Prob *P = &w->P;
    const int8_t *s = shape[below(&w->r, 5)];
    int i = -1;
    if ((int)below(&w->r, 100) < FL_NEAR) {
        if (w->empty > 0) {
            int k = (int)below(&w->r, (uint32_t)w->empty);
            for (i = 0; ; i++) if (w->st[i] < 0 && k-- == 0) break;
        } else
            for (int t = 0; t < 30; t++) {
                i = (int)below(&w->r, (uint32_t)P->n);
                if (w->st[i] >= 0 && mismatches(w, i, w->st[i])) break;
            }
    }
    if (i < 0) i = (int)below(&w->r, (uint32_t)P->n);
    const int cost = walk_cost(w);
    int slack = cost < best_cost + (o_join ? FL_BACK * JN_SLACK : FL_BACK) &&
                below(&w->r, 1000000) < (uint32_t)((o_join ? JN_WORSE : FL_WORSE) * 1e6);
    if (o_join && slack) slack += (int)below(&w->r, JN_SLACK);
    return refill(w, P->cell[i] / PUZZLE_SIDE - (int)below(&w->r, (uint32_t)s[0]),
                  P->cell[i] % PUZZLE_SIDE - (int)below(&w->r, (uint32_t)s[1]), s[0], s[1], slack);
}

/* -- Whole columns and rows of a filled board --------------------------------- */

/* Lifts a group of neighbouring whole columns and searches every way to put
   back more pieces, from both ends: a refill with at most `limit` empty cells
   has limit/2 or fewer in the first half, or fewer than that many in the other
   one, so each search starts with half the empty cells allowed. */
typedef struct {
    Walk    *w;
    Clk     *ck;
    double   until;
    int      m, half, first, limit;             /* first: empty cells before `half` */
    uint8_t  cell[GR_MAX];                      /* region index, in search order */
    int8_t   pos[NC];
    int16_t  cur[GR_MAX], best[GR_MAX];
    uint64_t nodes;
    bool     found, stop;
} Group;

static void group_dfs(Group *s, int k, int empty, int first, uint64_t dead) {
    while (k < s->m && (dead >> k & 1)) s->cur[k++] = -1;
    if (k == s->m) {
        s->found = true; s->limit = empty - 1;
        memcpy(s->best, s->cur, sizeof s->best);
        return;
    }
    if ((++s->nodes & 1023) == 0) {
        s->ck->work += 1024 * RF_WORK_GROUP;
        if (halted() || clk(s->ck) >= s->until) s->stop = true;
    }
    Walk *w = s->w;
    const Prob *P = &w->P;
    const int i = s->cell[k];
    uint64_t D[FL_W], T[FL_W];
    domain(w, i, D);
    for (int word = P->lo[i]; word < P->hi[i]; word++)
        for (uint64_t x = D[word]; x && !s->stop; x &= x - 1) {
            const int o = word * 64 + __builtin_ctzll(x);
            w->st[i] = s->cur[k] = (int16_t)o;
            take(w, o);
            uint64_t dd = dead;
            int e = empty, f = first;
            for (int d = 0; d < 4; d++) {
                const int j = P->nb[i][d];
                if (j < 0 || s->pos[j] <= k || (dd >> s->pos[j] & 1) || domain(w, j, T)) continue;
                dd |= 1ULL << s->pos[j]; e++; f += s->pos[j] < s->half;
            }
            if (e <= s->limit && f <= s->first) group_dfs(s, k + 1, e, f, dd);
            give(w, o);
            w->st[i] = -1;
        }
    if (!s->stop && empty < s->limit && (k >= s->half || first < s->first)) {
        s->cur[k] = -1;
        group_dfs(s, k + 1, empty + 1, first + (k < s->half), dead);
    }
}

typedef struct { uint64_t groups, full, gains, nodes; } GroupStat;      /* the last round's groups */

/* Every group of 1..--check_columns columns and rows with an empty cell, narrow ones
   first, until none can hold one more piece (or the time is over). */
static void group_pass(int16_t *g, const Clues *q, Walk *w, Clk *ck, double until, GroupStat *gs) {
    gs->groups = gs->full = 0;
    for (int W = 1; W <= o_check; W++)
        for (int u = 0; u < 2 * (PUZZLE_SIDE - W + 1); u++) {
            const int c0 = u / 2, turned = u & 1;
            bool open[NC] = { false };
            int m = 0, empty = 0, at[GR_MAX];
            for (int r = 0; r < PUZZLE_SIDE; r++)
                for (int j = 0; j < W; j++) {
                    const int x = cell_back(r * PUZZLE_SIDE + c0 + j, turned);
                    at[m++] = x; open[x] = true; empty += g[x] < 0;
                }
            if (!empty) continue;
            gs->groups++;
            if (halted() || clk(ck) >= until) continue;
            walk_init(w, g, open, q, (RNG){ { 1, 1 } });
            for (int i = 0; i < w->P.n; i++) if (w->st[i] >= 0) { give(w, w->st[i]); w->st[i] = -1; }
            Group s = { .w = w, .ck = ck, .until = until, .m = m, .limit = empty - 1 };
            for (int back = 0; back < 2 && !s.found && !s.stop; back++) {
                s.half = back ? m - m / W / 2 * W : m / W / 2 * W;
                s.first = back ? (s.limit + 1) / 2 - 1 : s.limit / 2;
                if (s.first < 0) continue;
                uint64_t dead = 0, T[FL_W];
                int e = 0, f = 0;
                for (int k = 0; k < m; k++) {
                    s.cell[k] = (uint8_t)w->P.idx[at[back ? m - 1 - k : k]];
                    s.pos[s.cell[k]] = (int8_t)k;
                }
                for (int k = 0; k < m; k++)
                    if (!domain(w, s.cell[k], T)) { dead |= 1ULL << k; e++; f += k < s.half; }
                if (e <= s.limit && f <= s.first) group_dfs(&s, 0, e, f, dead);
            }
            gs->nodes += s.nodes;
            gs->full += !s.stop;
            if (!s.found) continue;
            for (int k = 0; k < m; k++) {
                const int o = s.best[k];
                g[w->P.cell[s.cell[k]]] = (int16_t)(o < 0 ? -1 : w->P.pc[o >> 2] * 4 + (o & 3));
            }
            gs->gains++;
            gs->groups = gs->full = 0;
            W = 0;                              /* from the narrow ones again */
            break;
        }
}

/* -- Small core swaps -------------------------------------------------------- */

/* 1-3 neighbouring placed pieces that others can replace, each of them
   changed, with every joint still matched. */
typedef struct { int n; uint8_t cell[3]; int16_t from[3], to[3]; } Swap;

typedef struct {
    const int16_t *g;
    const Clues   *q;
    bool           free[NC];                    /* piece off the board or in the window */
    int            n, cell[3];
    int16_t        to[3];
    Swap          *out;
    int           *nout;
} SwapSearch;

static void swap_dfs(SwapSearch *s, int k) {
    if (*s->nout == RF_MAX_SWAPS) return;
    if (k >= s->n || k >= 3) {
        Swap *w = &s->out[(*s->nout)++];
        w->n = s->n;
        for (int i = 0; i < s->n; i++) {
            w->cell[i] = (uint8_t)s->cell[i]; w->from[i] = s->g[s->cell[i]]; w->to[i] = s->to[i];
        }
        return;
    }
    const int x = s->cell[k];
    int want[4];
    for (int d = 0; d < 4; d++) {
        const int y = cell_at(x, d);
        want[d] = y < 0 ? 0 : -1;
        if (y < 0) continue;
        int in = -1;
        for (int i = 0; i < s->n; i++) if (s->cell[i] == y) in = i;
        if (in >= 0) { if (in < k) want[d] = g_side[s->to[in]][d ^ 2]; }
        else if (s->g[y] >= 0) want[d] = g_side[s->g[y]][d ^ 2];
    }
    for (int p = 0; p < NC; p++) {
        if (!s->free[p] || clue_piece(s->q, p)) continue;
        for (int r = 0; r < 4; r++) {
            const uint8_t *e = g_side[p * 4 + r];
            bool ok = p * 4 + r != s->g[x];
            for (int d = 0; d < 4 && ok; d++) ok = want[d] < 0 ? e[d] != 0 : e[d] == want[d];
            if (!ok) continue;
            s->free[p] = false; s->to[k] = (int16_t)(p * 4 + r);
            swap_dfs(s, k + 1);
            s->free[p] = true;
        }
    }
}

static int find_swaps(const int16_t *g, const Clues *q, Swap *out) {
    SwapSearch s = { .g = g, .q = q, .out = out };
    int n = 0;
    s.nout = &n;
    bool pool[NC];
    memset(pool, true, sizeof pool);
    for (int x = 0; x < NC; x++) if (g[x] >= 0) pool[g[x] >> 2] = false;
    for (int len = 1; len <= 3; len++)
        for (int x = 0; x < NC; x++)
            for (int d = 0; d < (len > 1 ? 2 : 1); d++) {       /* upward, rightward */
                int y = x, k = 0;
                for (; k < len && y >= 0 && g[y] >= 0 && clue_cell(q, y) < 0; k++) {
                    s.cell[k] = y;
                    y = cell_at(y, d);
                }
                if (k < len) continue;
                s.n = len;
                memcpy(s.free, pool, sizeof pool);
                for (int i = 0; i < len; i++) s.free[g[s.cell[i]] >> 2] = true;
                swap_dfs(&s, 0);
            }
    return n;
}

/* Applies each swap that still fits with chance 1/2. */
static int apply_swaps(int16_t *g, const Swap *sw, int n, RNG *r) {
    bool on[NC] = { false };
    for (int x = 0; x < NC; x++) if (g[x] >= 0) on[g[x] >> 2] = true;
    int done = 0;
    const int at = n ? (int)below(r, (uint32_t)n) : 0;
    for (int t = 0; t < n; t++) {
        const Swap *s = &sw[(at + t) % n];
        if (rng_next(r) >> 63) continue;
        bool ok = true;
        for (int i = 0; i < s->n && ok; i++) ok = g[s->cell[i]] == s->from[i];
        if (!ok) continue;
        for (int i = 0; i < s->n; i++) on[s->from[i] >> 2] = false;
        for (int i = 0; i < s->n && ok; i++) ok = !on[s->to[i] >> 2];
        for (int i = 0; i < s->n; i++) g[s->cell[i]] = s->to[i];
        for (int i = 0; i < s->n && ok; i++)
            for (int d = 0; d < 4 && ok; d++) {
                const int y = cell_at(s->cell[i], d);
                ok = y < 0 || g[y] < 0 || g_side[g[y]][d ^ 2] == g_side[s->to[i]][d];
            }
        for (int i = 0; i < s->n; i++) {
            if (!ok) g[s->cell[i]] = s->from[i];
            on[(ok ? s->to[i] : s->from[i]) >> 2] = true;
        }
        done += ok;
    }
    return done;
}

/* -- Sources: the board and its twins ---------------------------------------- */

typedef struct {
    int16_t  g[NC];                             /* before the fill */
    int      side, start, W;                    /* a twin's block; W = 0: the board */
    int      changed;                           /* cells unlike the board's */
    const int16_t *kept;                        /* --holes: pieces its next try puts back, or NULL */
    int      tries;
    int      nsw;
    Swap    *sw;
    CandList l;
} Src;

typedef struct { uint64_t steps, tries; double sec; } FillStat;

static void src_init(Src *s, const int16_t *g, const Clues *q, int cap) {
    memset(s, 0, sizeof *s);
    memcpy(s->g, g, sizeof s->g);
    s->l.cap = cap;
    s->l.c = xmalloc((size_t)cap * sizeof *s->l.c);
    if (o_swaps && !o_breaks) {
        Swap *t = xmalloc(RF_MAX_SWAPS * sizeof *t);
        s->nsw = find_swaps(g, q, t);
        s->sw = xmalloc((size_t)(s->nsw + 1) * sizeof *t);
        memcpy(s->sw, t, (size_t)s->nsw * sizeof *t);
        free(t);
    }
}
static void src_free(Src *s) { free(s->l.c); free(s->sw); }

/* The cells a try may fill: the empty ones, --halo layers of placed cells
   around them, and more layers while they are fewer than RF_MIN_OPEN (not
   under --holes_only). */
static void open_region(const int16_t *g, const Clues *q, bool *open) {
    int n = 0;
    for (int x = 0; x < NC; x++) n += open[x] = g[x] < 0;
    for (int k = 0; k < o_halo || (n && n < RF_MIN_OPEN && !o_holes_only); k++) {
        bool was[NC];
        int n0 = n;
        memcpy(was, open, sizeof was);
        for (int x = 0; x < NC; x++) {
            if (was[x] || clue_cell(q, x) >= 0) continue;
            for (int d = 0; d < 4 && !open[x]; d++) {
                const int y = cell_at(x, d);
                open[x] = y >= 0 && was[y];
            }
            n += open[x];
        }
        if (n == n0) break;
    }
}

/* --holes: the freed pieces go back where they still fit. */
static void put_back(const Src *s, const Clues *q, int16_t *g) {
    if (!s->kept) return;
    bool on[NC] = { false };
    int room = o_breaks - count_board(g).breaks;
    for (int x = 0; x < NC; x++) if (g[x] >= 0) on[g[x] >> 2] = true;
    for (int x = 0; x < NC; x++) {
        const int o = s->kept[x], need = clue_cell(q, x);
        if (!o_hole[x] || g[x] >= 0 || o < 0 || on[o >> 2] || (need >= 0 ? o != need : clue_piece(q, o >> 2)))
            continue;
        int m = 0;
        for (int d = 0; d < 4; d++) {
            const int y = cell_at(x, d);
            m += y >= 0 && g[y] >= 0 && g_side[g[y]][d ^ 2] != g_side[o][d];
        }
        if (m > room) continue;
        g[x] = (int16_t)o; on[o >> 2] = true; room -= m;
    }
}

/* One try of `sec` seconds; every board at the source's best level is offered
   to its list, and the try's own best at the end. */
static void src_try(Src *s, Walk *w, const Clues *q, Clk *ck, double sec, RNG r, FillStat *fs) {
    const double t0 = clk(ck);
    int16_t g[NC], b[NC];
    bool open[NC];
    memcpy(g, s->g, sizeof g);
    if (s->tries++ && s->nsw) apply_swaps(g, s->sw, s->nsw, &r);
    open_region(g, q, open);
    put_back(s, q, g);
    walk_init(w, g, open, q, r);
    Cand c;
    if (s->tries == 1) { cand_make(&c, g); cand_add(&s->l, &c); }
    int best = walk_cost(w);
    int64_t mine = INT64_MAX;
    int16_t *bst = b;
    bool have = false;
    uint64_t seen[1024];
    memset(seen, 0, sizeof seen);
    uint64_t steps = 0, work = 0;
    while (w->P.n) {
        if ((steps & 63) == 0) {
            ck->work += (w->total - work) * RF_WORK_FILL; work = w->total;
            if (clk(ck) - t0 >= sec || halted()) break;
        }
        steps++;
        if (!walk_step(w, best)) continue;
        const int cost = walk_cost(w);
        if (cost < best) best = cost;
        const int brk = w->brk + w->fixed_brk;
        const int64_t k = cand_key(cost_of(w->empty, w->loose), brk, 0);
        const Cand *top = s->l.n ? &s->l.c[0] : NULL;
        if (top && k <= key_part(top, 0)) {
            uint64_t *z = &seen[w->hash >> 54];
            if (*z != w->hash) {
                *z = w->hash;
                int16_t now[NC];
                walk_board(w, g, open, now);
                cand_make(&c, now);
                cand_add(&s->l, &c);
            }
            have = false; mine = k;
            if (!w->empty && !brk) break;       /* solved */
        } else if (k < mine) {
            mine = k; have = true;
            walk_board(w, g, open, bst);
        }
    }
    if (have) { cand_make(&c, bst); cand_add(&s->l, &c); }
    fs->steps += steps; fs->tries++; fs->sec += clk(ck) - t0;
}

/* -- Sliding windows: whole columns grown from a side ------------------------- */

/* Orientations by the kind of cell (which frame sides it touches), the colour
   below, and the colour beside it (ANY = nothing there): beside = the left in
   half 0, the right in half 1, for windows searched right to left. */
static uint16_t *g_sl;
static uint32_t  g_sl_off[2][16][NUM_COLORS_TOTAL][NCOL + 1];
static uint8_t   g_sl_cell[4][NC];              /* a cell of the turned board -> the board's */

static inline int sl_kind(int r, int c) {
    return (r == 0) | (r == PUZZLE_SIDE - 1) << 1 | (c == 0) << 2 | (c == PUZZLE_SIDE - 1) << 3;
}

static void sl_build(void) {
    for (int k = 0; k < 4; k++) for (int x = 0; x < NC; x++) g_sl_cell[k][x] = (uint8_t)cell_back(x, k);
    static const int line[3] = { PUZZLE_SIDE / 2, 0, PUZZLE_SIDE - 1 };
    for (int fill = 0; fill < 2; fill++) {
        uint32_t at = 0;
        for (int u = 0; u < 2 * 9; u++) {
            const int back = u / 9, r = line[u % 9 / 3], c = line[u % 3];
            for (int b = 0; b < NUM_COLORS_TOTAL; b++) {
                uint32_t *off = g_sl_off[back][sl_kind(r, c)][b];
                for (int l = 0; l < NCOL; l++) {
                    off[l] = at;
                    for (int o = 0; o < NC * 4; o++) {
                        if (g_side[o][2] != b || (l != ANY && g_side[o][back ? 1 : 3] != l) ||
                            !seats(o, r * PUZZLE_SIDE + c)) continue;
                        if (fill) g_sl[at] = (uint16_t)o;
                        at++;
                    }
                }
                off[NCOL] = at;
            }
        }
        if (!fill) g_sl = xmalloc((at + 1) * sizeof *g_sl);
    }
}

typedef struct {
    int16_t  g[NC], need[NC];                   /* the board; the clue a cell must take, or -1 */
    uint64_t used[4];                           /* pieces on the board, and the clues */
    int      empty;
    uint64_t hash;
    RNG      r;
    /* the window, on the board turned so that its columns grow upward */
    int      k, c0, W, rows, best, ties;
    bool     back, stop, ended[SL_MAX_W];       /* back: rows searched right to left */
    int      lo[SL_MAX_W], hi[SL_MAX_W];        /* rows of a column that are open */
    int16_t  a[PUZZLE_SIDE][SL_MAX_W + 2];      /* with the columns beside it; -2 = the frame */
    int16_t  keep[PUZZLE_SIDE][SL_MAX_W];
    uint64_t nodes, total;
} Slide;

static inline int turned(int o, int k) { return o < 0 ? -1 : (o & ~3) | ((o + k) & 3); }

static void slide_leaf(Slide *s, int empty) {
    if (empty < s->best) { s->best = empty; s->ties = 0; }
    s->ties++;
    if (below(&s->r, (uint32_t)s->ties) == 0)
        for (int j = 0; j < s->W; j++)
            for (int r = s->lo[j]; r < s->hi[j]; r++) s->keep[r][j] = s->a[r][j + 1];
    if (s->ties >= SL_TIES) s->stop = true;
}

/* Row by row, pieces from a random one on, ending the column last: all its
   cells from there on stay empty. */
static void slide_dfs(Slide *s, int r, int jj, int empty) {
    int j;
    for (;; jj++) {
        if (jj == s->W) { jj = 0; if (++r >= s->rows) { slide_leaf(s, empty); return; } }
        j = s->back ? s->W - 1 - jj : jj;
        if (!s->ended[j] && r >= s->lo[j] && r < s->hi[j]) break;
    }
    if (++s->nodes > SL_CAP) { s->stop = true; return; }
    const int prev = s->back ? 1 : 3, next = prev ^ 2;
    const int p = s->a[r][s->back ? j + 2 : j], n = s->a[r][s->back ? j : j + 2];
    const int cb = r ? g_side[s->a[r - 1][j + 1]][0] : 0;
    const int cp = p == -2 ? 0 : p < 0 ? ANY : g_side[p][next];
    const int cn = n < 0 ? -1 : g_side[n][prev];
    const int ct = r + 1 == s->hi[j] && r + 1 < PUZZLE_SIDE ? g_side[s->a[r + 1][j + 1]][2] : -1;
    const uint32_t *off = g_sl_off[s->back][sl_kind(r, s->c0 + j)][cb];
    const uint32_t m = off[cp + 1] - off[cp], at = m ? below(&s->r, m) : 0;
    const int need = s->need[g_sl_cell[s->k][r * PUZZLE_SIDE + s->c0 + j]];
    for (uint32_t i = 0; i < m && !s->stop; i++) {
        const int o = g_sl[off[cp] + (at + i) % m];
        if ((cn >= 0 && g_side[o][next] != cn) || (ct >= 0 && g_side[o][0] != ct)) continue;
        if (need >= 0 ? o != turned(need, s->k) : s->used[o >> 8] >> (o >> 2 & 63) & 1) continue;
        s->used[o >> 8] |= 1ULL << (o >> 2 & 63);
        s->a[r][j + 1] = (int16_t)o;
        slide_dfs(s, r, jj + 1, empty);
        s->a[r][j + 1] = -1;
        if (need < 0) s->used[o >> 8] &= ~(1ULL << (o >> 2 & 63));
    }
    const int more = s->hi[j] - r;
    if (s->stop || empty + more > s->best) return;
    for (int y = r; y < s->hi[j]; y++)          /* a clue is never left out */
        if (s->need[g_sl_cell[s->k][y * PUZZLE_SIDE + s->c0 + j]] >= 0) return;
    s->ended[j] = true;
    slide_dfs(s, r, jj + 1, empty + more);
    s->ended[j] = false;
}

/* Frees columns c0..c0+W-1 of the board turned k times, each from the frame to
   its first empty cells (depth > 0: only the last `depth` pieces of them), and
   puts back the best refill, at most `slack` pieces fewer. True if it moved. */
static bool slide_window(Slide *s, int k, int c0, int W, int depth, int slack) {
    const uint8_t *X = g_sl_cell[k];
    int empty0 = 0, empty1 = 0, first = PUZZLE_SIDE;
    s->k = k; s->c0 = c0; s->W = W; s->rows = 0;
    s->back = rng_next(&s->r) >> 63;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = c0 - 1; c <= c0 + W; c++)
            s->a[r][c - c0 + 1] = (int16_t)(c < 0 || c >= PUZZLE_SIDE ? -2 : turned(s->g[X[r * PUZZLE_SIDE + c]], k));
    for (int j = 0; j < W; j++) {
        int h = 0;
        while (h < PUZZLE_SIDE && s->a[h][j + 1] >= 0) h++;
        s->lo[j] = depth && h > depth ? h - depth : 0;
        for (s->hi[j] = h; s->hi[j] < PUZZLE_SIDE && s->a[s->hi[j]][j + 1] < 0; s->hi[j]++) empty0++;
        s->ended[j] = false;
        if (s->hi[j] > s->rows) s->rows = s->hi[j];
        if (s->lo[j] < first) first = s->lo[j];
    }
    s->total += 20;
    if (!empty0) return false;
#define OPEN_CELLS for (int j = 0; j < W; j++) for (int r = s->lo[j]; r < s->hi[j]; r++)
    OPEN_CELLS {
        const int o = s->a[r][j + 1];
        if (o >= 0 && s->need[X[r * PUZZLE_SIDE + c0 + j]] < 0) s->used[o >> 8] &= ~(1ULL << (o >> 2 & 63));
        s->a[r][j + 1] = -1;
    }
    s->best = empty0 + slack; s->ties = 0; s->nodes = 0; s->stop = false;
    slide_dfs(s, first, 0, 0);
    s->total += s->nodes;
    bool moved = false;
    OPEN_CELLS {
        const int x = X[r * PUZZLE_SIDE + c0 + j], old = s->g[x];
        const int o = s->ties ? turned(s->keep[r][j], 4 - k) : old;
        if (o != old) {
            moved = true;
            if (old >= 0) s->hash ^= z_hash(x, old);
            if (o >= 0) s->hash ^= z_hash(x, o);
            s->g[x] = (int16_t)o;
        }
        if (o >= 0) s->used[o >> 8] |= 1ULL << (o >> 2 & 63); else empty1++;
    }
#undef OPEN_CELLS
    s->empty += empty1 - empty0;
    return moved;
}

/* Without --sides the columns grow from the two sides that face each other
   across the short way of the empty region. Its empty cells then stay in few
   groups; all four sides leave as many, scattered. */
static const char *slide_sides(const int16_t *g) {
    bool col[PUZZLE_SIDE] = { false }, row[PUZZLE_SIDE] = { false };
    int n = 0;
    if (*o_sides) return o_sides;
    for (int x = 0; x < NC; x++) if (g[x] < 0) row[x / PUZZLE_SIDE] = col[x % PUZZLE_SIDE] = true;
    for (int k = 0; k < PUZZLE_SIDE; k++) n += col[k] - row[k];
    return n >= 0 ? "bt" : "lr";
}

/* One try of `sec` seconds: sweeps with a random width, side and direction, or
   the windows of --columns in their order. */
static void slide_try(Src *s, Slide *S, const Clues *q, Clk *ck, double sec, RNG r, FillStat *fs) {
    const double t0 = clk(ck);
    memset(S, 0, sizeof *S);
    memcpy(S->g, s->g, sizeof S->g);
    if (s->tries++ && s->nsw) apply_swaps(S->g, s->sw, s->nsw, &r);
    put_back(s, q, S->g);
    S->r = r;
    for (int x = 0; x < NC; x++) {
        S->need[x] = (int16_t)clue_cell(q, x);
        if (S->g[x] < 0) S->empty++; else S->used[S->g[x] >> 8] |= 1ULL << (S->g[x] >> 2 & 63);
    }
    for (int k = 0; k < q->n; k++) S->used[q->o[k] >> 8] |= 1ULL << (q->o[k] >> 2 & 63);
    Cand c;
    if (s->tries == 1) { cand_make(&c, S->g); cand_add(&s->l, &c); }
    const char *sides = slide_sides(s->g);
    const uint32_t ns = (uint32_t)strlen(sides);
    int best = S->empty, k = 0, W = 0, n = 0, at = 0, step = 0;
    int64_t mine = INT64_MAX;
    int16_t bst[NC];
    bool have = false;
    uint64_t seen[1024], steps = 0, work = 0;
    memset(seen, 0, sizeof seen);
    while (S->empty) {
        if ((steps & 15) == 0) {
            ck->work += (S->total - work) * RF_WORK_SLIDE; work = S->total;
            if (clk(ck) - t0 >= sec || halted()) break;
        }
        steps++;
        if (!n) {                               /* a new sweep */
            k = side_turns(sides[below(&S->r, ns)]);
            W = o_strip[below(&S->r, (uint32_t)o_nstrip)];
            n = o_nstarts ? o_nstarts : PUZZLE_SIDE - W + 1;
            step = o_nstarts || below(&S->r, 2) ? 1 : -1;
            at = step > 0 ? 0 : n - 1;
        }
        int c0 = o_nstarts ? o_starts[at] : at;
        at += step; n--;
        if (o_nstarts) {                        /* the board's own columns (rows) */
            if (c0 + W > PUZZLE_SIDE) c0 = PUZZLE_SIDE - W;
            const int x = cell_back(0, k);
            if ((k & 1 ? x / PUZZLE_SIDE : x % PUZZLE_SIDE) != 0) c0 = PUZZLE_SIDE - W - c0;
        }
        const int depth = below(&S->r, 1000000) < (uint32_t)(SL_FULL * 1e6) ? 0 : 1 + (int)below(&S->r, SL_DEPTH);
        const int slack = S->empty < best + FL_BACK && below(&S->r, 1000000) < (uint32_t)(FL_WORSE * 1e6);
        if (!slide_window(S, k, c0, W, depth, slack)) continue;
        if (S->empty < best) best = S->empty;
        const int64_t v = cand_key(S->empty, 0, 0);
        if (v <= key_part(&s->l.c[0], 0)) {
            uint64_t *z = &seen[S->hash >> 54];
            if (*z != S->hash) { *z = S->hash; cand_make(&c, S->g); cand_add(&s->l, &c); }
            have = false; mine = v;
        } else if (v < mine) { mine = v; have = true; memcpy(bst, S->g, sizeof bst); }
    }
    if (have) { cand_make(&c, bst); cand_add(&s->l, &c); }
    fs->steps += steps; fs->tries++; fs->sec += clk(ck) - t0;
}

/* -- Twins: complete re-tilings of a block ----------------------------------- */

typedef struct { int turns, c0, W, n, line; } Block;    /* line: start, input frame */

typedef struct { uint16_t o; uint8_t top, side; } BkEnt;

typedef struct {
    int      below, prev;                       /* index in the block, or -1 */
    int      cb, cp;                            /* the colours shown then (ANY) */
    uint32_t off[NCOL * NCOL + 1];
} BkCell;

typedef struct {
    int      n, ncore;                          /* ncore: the last deep cell, plus 1 */
    uint8_t  cell[NC];
    bool     deep[NC];
    int16_t  orig[NC], cur[NC];
    uint8_t  top[NC], side[NC];                 /* colours shown up, and onward in the row */
    BkCell   c[NC];
    BkEnt   *ent;
    uint64_t used[4];
    int      ndeep;                             /* deep cells changed so far */
    uint64_t nodes, found, last;                /* last: nodes at the last twin */
    double   until, frac;
    bool     stop, sample;                      /* sample: leave a dry or drained corner */
    Clk     *ck;
    /* the twins kept: a uniform sample when there are more than cap */
    int      cap, kept;
    int16_t (*keep)[NC];
    RNG      r;
} Bk;

static void bk_leaf(Bk *b) {
    b->found++;
    b->last = b->nodes;
    if (b->sample && b->found >= RF_BURST) { b->stop = true; b->frac = 0.0; }
    int at = b->kept;
    if (b->kept == b->cap) {
        const uint64_t k = rng_next(&b->r) % b->found;
        if (k >= (uint64_t)b->cap) return;
        at = (int)k;
    } else b->kept++;
    memcpy(b->keep[at], b->cur, (size_t)b->n * sizeof b->cur[0]);
}

static void bk_dfs(Bk *b, int k) {
    if (k == b->ncore && !b->ndeep) return;     /* the core as it was: not a twin */
    if (k == b->n) { bk_leaf(b); return; }
    if ((++b->nodes & 8191) == 0) {
        b->ck->work += 8192;
        if (clk(b->ck) >= b->until || halted() || (b->sample && b->nodes - b->last > RF_DRY)) {
            b->stop = true; b->frac = 0.0;
            return;
        }
    }
    const BkCell *c = &b->c[k];
    const int cb = c->below >= 0 ? b->top[c->below]  : c->cb;
    const int cp = c->prev  >= 0 ? b->side[c->prev] : c->cp;
    const uint32_t a = c->off[cb * NCOL + cp], z = c->off[cb * NCOL + cp + 1];
    for (uint32_t i = a; i < z; i++) {
        const BkEnt e = b->ent[i];
        const int p = e.o >> 2;
        if (b->used[p >> 6] >> (p & 63) & 1) continue;
        b->used[p >> 6] |= 1ULL << (p & 63);
        const int dd = b->deep[k] && (int16_t)e.o != b->orig[k];
        b->cur[k] = (int16_t)e.o; b->top[k] = e.top; b->side[k] = e.side;
        b->ndeep += dd;
        bk_dfs(b, k + 1);
        b->ndeep -= dd;
        b->used[p >> 6] &= ~(1ULL << (p & 63));
        if (b->stop) { b->frac = ((double)(i - a) + b->frac) / (double)(z - a); return; }
    }
}

/* Candidate lists of every cell by the colours below and beside it. Rows go
   up from the frame, each from the side with more placed neighbours outside
   the block, so that the cell matching three sides is rare (4-5 times fewer
   nodes than from the other side). A piece
   is dropped when a side facing a cell of the block shows a colour no piece of
   that cell shows back, again and again until nothing changes. */
static bool bk_build(Bk *b, const int16_t *g, const bool *deep, const Block *bl, const Clues *q,
                     RNG *r) {
    int at[NC];
    for (int x = 0; x < NC; x++) at[x] = -1;
    int run[PUZZLE_SIDE];
    b->n = 0; b->ncore = 0;
    for (int j = 0; j < bl->W; j++)
        for (run[j] = 0; run[j] < PUZZLE_SIDE &&
                         g[run[j] * PUZZLE_SIDE + bl->c0 + j] >= 0; run[j]++) { }
    int wall_l = 0, wall_r = 0;
    for (int row = 0; row < run[0]; row++)
        wall_l += bl->c0 > 0 && g[row * PUZZLE_SIDE + bl->c0 - 1] >= 0;
    for (int row = 0; row < run[bl->W - 1]; row++)
        wall_r += bl->c0 + bl->W < PUZZLE_SIDE && g[row * PUZZLE_SIDE + bl->c0 + bl->W] >= 0;
    const bool back = wall_r > wall_l;          /* right to left */
    const int prev = back ? 1 : 3, onward = prev ^ 2;
    for (int row = 0; row < PUZZLE_SIDE; row++)
        for (int jj = 0; jj < bl->W; jj++) {
            const int j = back ? bl->W - 1 - jj : jj;
            if (row >= run[j]) continue;
            const int x = row * PUZZLE_SIDE + bl->c0 + j;
            at[x] = b->n;
            b->orig[b->n] = g[x];
            b->deep[b->n] = deep[x];
            b->cell[b->n++] = (uint8_t)x;
            if (deep[x]) b->ncore = b->n;
        }
    if (!b->n || !b->ncore) return false;
    memset(b->used, 0, sizeof b->used);
    for (int x = 0; x < NC; x++)
        if (g[x] >= 0 && at[x] < 0) b->used[g[x] >> 8] |= 1ULL << (g[x] >> 2 & 63);

    uint16_t (*val)[NC * 4] = xmalloc((size_t)b->n * sizeof *val);
    int nv[NC], nb[NC][4], fc[NC][4];
    uint32_t show[NC][4];
    for (int k = 0; k < b->n; k++) {
        const int x = b->cell[k], need = clue_cell(q, x);
        for (int d = 0; d < 4; d++) {
            const int y = cell_at(x, d);
            nb[k][d] = y >= 0 ? at[y] : -1;
            fc[k][d] = y < 0 ? 0 : at[y] >= 0 || g[y] < 0 ? -1 : g_side[g[y]][d ^ 2];
            show[k][d] = 0;
        }
        nv[k] = 0;
        for (int o = 0; o < NC * 4; o++) {
            if (b->used[o >> 8] >> (o >> 2 & 63) & 1) continue;
            if (need >= 0 ? o != need : clue_piece(q, o >> 2)) continue;
            bool ok = seats(o, x);
            for (int d = 0; d < 4 && ok; d++) ok = fc[k][d] < 0 || g_side[o][d] == fc[k][d];
            if (!ok) continue;
            val[k][nv[k]++] = (uint16_t)o;
            for (int d = 0; d < 4; d++) show[k][d] |= 1u << g_side[o][d];
        }
    }
    for (bool more = true; more; ) {
        more = false;
        for (int k = 0; k < b->n; k++) {
            int m = 0;
            uint32_t s[4] = { 0, 0, 0, 0 };
            for (int i = 0; i < nv[k]; i++) {
                const int o = val[k][i];
                bool ok = true;
                for (int d = 0; d < 4 && ok; d++)
                    ok = nb[k][d] < 0 || (show[nb[k][d]][d ^ 2] >> g_side[o][d] & 1);
                if (!ok) continue;
                val[k][m++] = (uint16_t)o;
                for (int d = 0; d < 4; d++) s[d] |= 1u << g_side[o][d];
            }
            if (m != nv[k]) { nv[k] = m; more = true; memcpy(show[k], s, sizeof s); }
        }
    }
    size_t total = 0;
    for (int k = 0; k < b->n; k++) total += (size_t)nv[k];
    b->ent = xrealloc(b->ent, (total + 1) * sizeof *b->ent);
    uint32_t pos = 0;
    for (int k = 0; k < b->n; k++) {
        BkCell *c = &b->c[k];
        const int x = b->cell[k];
        const int bx = cell_at(x, 2), px = cell_at(x, prev);
        c->below = bx >= 0 ? at[bx] : -1;
        c->prev  = px >= 0 ? at[px] : -1;
        c->cb = bx < 0 ? 0 : g[bx] < 0 ? ANY : g_side[g[bx]][0];
        c->cp = px < 0 ? 0 : g[px] < 0 ? ANY : g_side[g[px]][onward];
        const bool any = c->prev < 0 && c->cp == ANY;
        for (int i = nv[k] - 1; i > 0; i--) {   /* a random order of its own */
            const int j = (int)below(r, (uint32_t)i + 1);
            const uint16_t t = val[k][i]; val[k][i] = val[k][j]; val[k][j] = t;
        }
        uint32_t n[NCOL * NCOL];
        memset(n, 0, sizeof n);
#define BK_KEY(o) (g_side[o][2] * NCOL + (any ? ANY : g_side[o][prev]))
        for (int i = 0; i < nv[k]; i++) n[BK_KEY(val[k][i])]++;
        for (int z = 0; z < NCOL * NCOL; z++) { c->off[z] = pos; pos += n[z]; n[z] = c->off[z]; }
        c->off[NCOL * NCOL] = pos;
        for (int i = 0; i < nv[k]; i++) {
            const int o = val[k][i];
            b->ent[n[BK_KEY(o)]++] = (BkEnt){ (uint16_t)o, g_side[o][0], g_side[o][onward] };
        }
#undef BK_KEY
    }
    free(val);
    return true;
}

/* deep = at least `core` steps from the nearest empty cell. */
static void deep_cells(const int16_t *g, int core, bool *deep) {
    int dist[NC], queue[NC], head = 0, tail = 0;
    for (int x = 0; x < NC; x++) { dist[x] = g[x] < 0 ? 0 : -1; if (g[x] < 0) queue[tail++] = x; }
    while (head < tail) {
        const int x = queue[head++];
        for (int d = 0; d < 4; d++) {
            const int y = cell_at(x, d);
            if (y >= 0 && dist[y] < 0) { dist[y] = dist[x] + 1; queue[tail++] = y; }
        }
    }
    for (int x = 0; x < NC; x++) deep[x] = dist[x] >= core;
}

static int block_cmp(const void *pa, const void *pb) {
    const Block *a = pa, *b = pb;
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    if (a->turns != b->turns) return a->turns < b->turns ? -1 : 1;
    return (a->c0 > b->c0) - (a->c0 < b->c0);
}

/* Every block with a deep cell, smallest first, listed once whatever side
   names it. */
static int list_blocks(const int16_t *g, Block *out) {
    int n = 0;
    uint64_t seen[RF_MAX_BLOCKS];
    const char *sides = *o_sides ? o_sides : "blrt";
    for (const char *s = sides; *s; s++) {
        const int k = side_turns(*s);
        int16_t t[NC];
        bool deep[NC];
        turns(g, k, t);
        deep_cells(t, o_core, deep);
        for (int wi = 0; wi < o_nwidths; wi++) {
            const int W = o_widths[wi];
            for (int c0 = 0; c0 + W <= PUZZLE_SIDE && n < RF_MAX_BLOCKS; c0++) {
                Block b = { .turns = k, .c0 = c0, .W = W };
                uint64_t h = 0;
                bool core = false;
                int line = PUZZLE_SIDE;
                for (int c = c0; c < c0 + W; c++) {
                    for (int r = 0; r < PUZZLE_SIDE; r++) {
                        const int x = r * PUZZLE_SIDE + c;
                        if (t[x] < 0) break;
                        const int y = cell_back(x, k);
                        h ^= splitmix64((uint64_t)y + 1);
                        b.n++;
                        core |= deep[x];
                    }
                    const int y = cell_back(c, k), at = k & 1 ? y / PUZZLE_SIDE : y % PUZZLE_SIDE;
                    if (at < line) line = at;
                }
                b.line = line;
                bool dup = false;
                for (int i = 0; i < n && !dup; i++) dup = seen[i] == h;
                if (!core || dup) continue;
                seen[n] = h;
                out[n++] = b;
            }
        }
    }
    qsort(out, (size_t)n, sizeof *out, block_cmp);
    return n;
}

/* -- One board ---------------------------------------------------------------- */

typedef struct {
    int16_t  g[NC];
    char    *id;
    uint64_t line, key;
    int      orient, lifted;
    int      freed;                             /* by --holes */
    int16_t *kept;                              /* the board before --holes, or NULL */
    Count    was;                               /* ... and its count */
} Input;

typedef struct {
    bool      started;
    Cand     *best; int nbest;                  /* the board's own fills */
    Src      *twin; int ntwin;
    int       nblock, nfull, nswap;
    uint64_t  found, nodes, starts;             /* twins, nodes, random starts of wide blocks */
    FillStat  fs;
    GroupStat gs;                               /* the best board's last check */
    double    sec, bsec;
} Result;

static Input  *g_in;
static size_t  g_nin;
static Result *g_res, *g_part;                  /* per board; per board and copy */
static const char SIDE_NAME[4] = { 'b', 'l', 't', 'r' };

typedef struct { Walk w; Bk b; Slide sl; } Work;        /* one per thread */

typedef struct { uint64_t *h; size_t cap, n; } HashSet;
static bool set_has(const HashSet *s, uint64_t h) {
    if (!s->cap) return false;
    for (size_t i = h & (s->cap - 1); s->h[i]; i = (i + 1) & (s->cap - 1)) if (s->h[i] == h) return true;
    return false;
}
static bool set_add(HashSet *s, uint64_t h) {           /* true: it was new */
    if (!h) h = 1;
    if (2 * (s->n + 1) > s->cap) {
        HashSet t = { calloc(s->cap ? 2 * s->cap : 1024, sizeof *t.h), s->cap ? 2 * s->cap : 1024, 0 };
        if (!t.h) fatal("out of memory");
        for (size_t i = 0; i < s->cap; i++) if (s->h[i]) set_add(&t, s->h[i]);
        free(s->h);
        *s = t;
    }
    size_t i = h & (s->cap - 1);
    for (; s->h[i]; i = (i + 1) & (s->cap - 1)) if (s->h[i] == h) return false;
    s->h[i] = h; s->n++;
    return true;
}
static HashSet g_inputs;                                /* canonical hashes of the input */

static uint64_t canon_key(const int16_t *g) {
    int16_t c[NC];
    canonical(g, c);
    const uint64_t h = board_hash(c, 0x5EED);
    return h ? h : 1;
}

static int src_cmp(const void *pa, const void *pb) {
    const Src *a = *(Src *const *)pa, *b = *(Src *const *)pb;
    const int64_t x = a->l.n ? key_of(&a->l.c[0]) : INT64_MAX, y = b->l.n ? key_of(&b->l.c[0]) : INT64_MAX;
    if (x != y) return x < y ? -1 : 1;
    return (a > b) - (a < b);                   /* one array: a fixed order */
}

/* One board's twin search. */
typedef struct {
    const Input *in;
    const Clues *q;
    Bk          *b;
    Clk         *ck;
    RNG         *r;
    Src         *tw;
    Result      *R;
    HashSet      seen;
} TwinRun;

/* One search of block bl, at most `sec` seconds: exact and in full, or one
   random corner of it. The new twins are added to the run's list. Returns the
   share of the tree covered. */
static double block_search(TwinRun *t, const Block *bl, double sec, bool sample, int *fresh) {
    Bk *b = t->b;
    const double now = clk(t->ck);
    int16_t g[NC];
    bool deep[NC];
    turns(t->in->g, bl->turns, g);
    deep_cells(g, sample && o_core < RF_DEEP ? RF_DEEP : o_core, deep);
    Clues q = *t->q;
    for (int k = 0; k < q.n; k++)               /* the clues in the turned frame */
        for (int x = 0; x < NC; x++)
            if (cell_back(x, bl->turns) == t->q->cell[k]) {
                q.cell[k] = x; q.o[k] = (t->q->o[k] & ~3) | ((t->q->o[k] + bl->turns) & 3);
            }
    b->ck = t->ck; b->sample = sample; b->until = now + sec;
    b->nodes = b->found = b->last = 0; b->kept = 0; b->ndeep = 0; b->stop = false; b->frac = 1.0;
    b->r = (RNG){ { rng_next(t->r), rng_next(t->r) } };
    if (bk_build(b, g, deep, bl, &q, t->r)) bk_dfs(b, 0);
    t->ck->work += b->nodes & 8191;
    if (!b->stop) b->frac = 1.0;
    t->R->found += b->found; t->R->nodes += b->nodes;
    *fresh = 0;
    for (int k = 0; k < b->kept && t->R->ntwin < o_max_twins; k++) {
        int16_t u[NC], v[NC];
        memcpy(u, g, sizeof u);
        for (int c = 0; c < b->n; c++) u[b->cell[c]] = b->keep[k][c];
        turns(u, (4 - bl->turns) & 3, v);
        const uint64_t h = canon_key(v);
        if (!set_add(&t->seen, h) || set_has(&g_inputs, h)) continue;
        (*fresh)++;
        t->tw = xrealloc(t->tw, (size_t)(t->R->ntwin + 1) * sizeof *t->tw);
        Src *s = &t->tw[t->R->ntwin++];
        src_init(s, v, t->q, 1);
        s->side = bl->turns; s->start = bl->line; s->W = bl->W;
        s->changed = cells_apart(t->in->g, v, NC);
    }
    if (g_verbose) {
        #pragma omp critical(report)
        printf("[block] line=%" PRIu64 " side=%c lines=%d-%d cells=%d twins=%" PRIu64 " new=%d nodes=%"
               PRIu64 " sec=%.3f %s%.3g\n", t->in->line, SIDE_NAME[bl->turns], bl->line,
               bl->line + bl->W - 1, b->n, b->found, *fresh, b->nodes, clk(t->ck) - now,
               sample ? "sampled=" : b->stop ? "covered=" : "done=", b->frac);
    }
    return b->frac;
}

/* The blocks of one board (this copy's: every copies-th), smallest first. A
   short probe finishes the small ones and estimates the others' full time; in
   half of the time left the others are searched to the end, shortest first, as
   far as they fit. The rest -- the wide ones, with far more combinations and
   nearly all the twins with a new core -- share the time after that as random
   starts, the block that gave most twins per second first. */
typedef struct { int k; double full, spent, got; } Wide;
static int wide_cmp(const void *pa, const void *pb) {
    const Wide *a = pa, *b = pb;
    return a->full != b->full ? (a->full > b->full) - (a->full < b->full) : (a->k > b->k) - (a->k < b->k);
}
static void find_twins(TwinRun *t, int copy, double until) {
    Block bl[RF_MAX_BLOCKS];
    Wide w[RF_MAX_BLOCKS];
    const int nb = list_blocks(t->in->g, bl);
    int nw = 0, mine = 0, fresh;
    for (int i = 0; i < nb; i++) mine += i % o_copies == copy;
    const double whole = until - clk(t->ck), half = until - whole / 2;
    const double probe = whole / 8 / (mine ? mine : 1);
#define ROOM (!halted() && clk(t->ck) < until && t->R->ntwin < o_max_twins)
    for (int i = 0; i < nb && ROOM; i++) {
        if (i % o_copies != copy) continue;
        const double t0 = clk(t->ck);
        const double f = block_search(t, &bl[i], probe, false, &fresh);
        t->R->nblock++;
        if (f >= 1.0) t->R->nfull++;
        else w[nw++] = (Wide){ i, (clk(t->ck) - t0) / fmax(f, 1e-30), 0, 0 };
    }
    qsort(w, (size_t)nw, sizeof *w, wide_cmp);
    int left = 0;
    for (int j = 0; j < nw; j++) {
        const double room = half - clk(t->ck);
        if (ROOM && w[j].full < room &&
            block_search(t, &bl[w[j].k], fmin(room, 4 * w[j].full), false, &fresh) >= 1.0) t->R->nfull++;
        else w[left++] = w[j];
    }
    nw = left;
    while (nw && ROOM) {
        int k = 0;
        for (int j = 1; j < nw; j++)
            if ((w[j].got + 1) / (w[j].spent + 0.5) > (w[k].got + 1) / (w[k].spent + 0.5)) k = j;
        const double t0 = clk(t->ck);
        t->R->starts++;
        if (block_search(t, &bl[w[k].k], until - t0, true, &fresh) >= 1.0) { w[k] = w[--nw]; continue; }
        w[k].spent += clk(t->ck) - t0 + 1e-6; w[k].got += fresh;
    }
#undef ROOM
}

/* One copy of one board: its fills, its twins, the race. */
static void run_item(size_t i, int copy, Work *W) {
    const Input *in = &g_in[i];
    Clk ck = { omp_get_wtime(), 0 };
    Clues q;
    clues_of(in->orient, &q);
    RNG r = rng_for(in->key ^ o_seed * 0x9E3779B97F4A7C15ULL, (uint32_t)copy, 0, 0);
    Result R;
    memset(&R, 0, sizeof R);
    Src me;
    src_init(&me, in->g, &q, o_ties);
    R.nswap = me.nsw;
    int empty = 0;
    for (int x = 0; x < NC; x++) empty += in->g[x] < 0;

    const bool check = o_check && !o_breaks;
    const double T = o_time * (check ? 1 - RF_CHECK_SHARE : 1);
    const double fill_until = o_twins ? T * RF_FILL_SHARE : T;
    const double twin_until = T * RF_BLOCK_SHARE;
    TwinRun t = { in, &q, &W->b, &ck, &r, NULL, &R, { NULL, 0, 0 } };
    const double try_sec = o_slide ? SL_TRY_SEC : FL_TRY_SEC;
#define TRY(src, t) do {                                                                  \
        (src)->kept = ((src)->tries + copy) % 2 ? NULL : in->kept;   /* every other try */ \
        const RNG own = { { rng_next(&r), rng_next(&r) } };                               \
        if (o_slide) slide_try(src, &W->sl, &q, &ck, t, own, &R.fs);                      \
        else         src_try(src, &W->w, &q, &ck, t, own, &R.fs);                         \
    } while (0)
    if (empty) {
        do { TRY(&me, fmin(try_sec, fmax(fill_until - clk(&ck), 0.01))); }
        while (clk(&ck) < fill_until && !halted() && me.l.c[0].empty + me.l.c[0].breaks > 0);
    } else {
        Cand c;
        cand_make(&c, in->g); cand_add(&me.l, &c);
    }
    if (o_twins && empty && !halted()) {
        const double b0 = clk(&ck);
        find_twins(&t, copy, twin_until);
        free(t.seen.h);
        R.bsec = clk(&ck) - b0;
        /* The race. */
        int n = R.ntwin + 1;
        Src **a = xmalloc((size_t)n * sizeof *a);
        for (int k = 0; k < R.ntwin; k++) a[k] = &t.tw[k];
        a[n - 1] = &me;
        bool first = true;
        while (!halted() && n > 0) {
            const double left = T - clk(&ck);
            if (left <= 0 && !first) break;
            int rounds = 1;
            for (int k = n; k > 1; k = (k + 1) / 2) rounds++;
            const double each = fmin(try_sec, fmax(left / rounds / n, 0.02));
            for (int k = 0; k < n && !halted(); k++) TRY(a[k], each);
            qsort(a, (size_t)n, sizeof *a, src_cmp);
            if (n > 1) n = (n + 1) / 2;
            first = false;
        }
        free(a);
    }
    if (check && empty && !halted()) {          /* on the best board of all */
        CandList *l = &me.l;
        for (int k = 0; k < R.ntwin; k++)
            if (t.tw[k].l.n && key_of(&t.tw[k].l.c[0]) < key_of(&l->c[0])) l = &t.tw[k].l;
        int16_t g[NC];
        memcpy(g, l->c[0].g, sizeof g);
        group_pass(g, &q, &W->w, &ck, o_time, &R.gs);
        if (R.gs.gains) { Cand c; cand_make(&c, g); cand_add(l, &c); }
        const double rest = o_time - clk(&ck);  /* a check that ended early */
        if (rest > 0.1 && !halted()) {
            const int64_t k0 = key_of(&me.l.c[0]);
            TRY(&me, rest);
            if (l == &me.l && key_of(&me.l.c[0]) < k0) R.gs.full = 0;   /* a new best, unchecked */
        }
    }
#undef TRY
    R.sec = omp_get_wtime() - ck.t0;

    R.started = true;
    R.best = me.l.c; R.nbest = me.l.n;
    R.twin = t.tw;
    me.l.c = NULL;
    src_free(&me);
    g_part[i * (size_t)o_copies + (size_t)copy] = R;
}

static int64_t cand_best(const Result *R) {
    int64_t k = key_of(&R->best[0]);
    for (int j = 0; j < R->ntwin; j++)
        if (R->twin[j].l.n && key_of(&R->twin[j].l.c[0]) < k) k = key_of(&R->twin[j].l.c[0]);
    return k;
}

/* A board's copies in one result, always in the order of the copies. */
static void merge_copies(size_t i) {
    Result *G = &g_res[i];
    for (int c = 0; c < o_copies; c++) {
        Result *R = &g_part[i * (size_t)o_copies + (size_t)c];
        if (!R->started) continue;
        if (!G->started) { *G = *R; continue; }
        G->sec += R->sec; G->bsec += R->bsec; G->found += R->found;
        G->nblock += R->nblock; G->nfull += R->nfull;
        G->nodes += R->nodes; G->starts += R->starts;
        if (cand_best(R) < cand_best(G)) G->gs = R->gs;
        G->fs.steps += R->fs.steps; G->fs.tries += R->fs.tries; G->fs.sec += R->fs.sec;
        CandList l = { G->best, G->nbest, o_ties };
        for (int k = 0; k < R->nbest; k++) cand_add(&l, &R->best[k]);
        G->nbest = l.n;
        free(R->best);
        for (int k = 0; k < R->ntwin; k++) {    /* another copy may have it already */
            Src *t = &R->twin[k];
            int j = 0;
            while (j < G->ntwin && memcmp(G->twin[j].g, t->g, sizeof t->g)) j++;
            if (j < G->ntwin) {
                if (t->l.n) cand_add(&G->twin[j].l, &t->l.c[0]);
                src_free(t);
                continue;
            }
            G->twin = xrealloc(G->twin, (size_t)(G->ntwin + 1) * sizeof *G->twin);
            G->twin[G->ntwin++] = *t;
        }
        free(R->twin);
    }
}

/* -- Output ------------------------------------------------------------------- */

static FILE *g_out, *g_tout;

/* The boards written, for the duplicate test: exact repeats by hash, and
   boards at most --dedup_diff cells from one written. The cells fall into d+1
   interleaved groups; two such boards agree on a whole group. */
static struct {
    HashSet   exact;
    int16_t (*b)[NC];
    size_t    n, cap;
    uint32_t *head, *next;                      /* per group hash; 0 = none */
    size_t    nhead;
} g_seen;

static bool is_new(const int16_t *g, uint64_t *exact, uint64_t *near) {
    if (o_dedup < 0) return true;
    int16_t c[NC];
    canonical(g, c);
    if (!set_add(&g_seen.exact, board_hash(c, 0x5EED))) { (*exact)++; return false; }
    if (!o_dedup) return true;
    const int d = o_dedup, ng = d + 1;
    uint64_t h[17] = { 0 };
    for (int x = 0; x < NC; x++) h[x % ng] ^= splitmix64((uint64_t)x << 11 | (uint64_t)(c[x] + 1));
    if (!g_seen.head) {
        g_seen.nhead = 1u << 20;
        g_seen.head = calloc(g_seen.nhead, sizeof *g_seen.head);
        if (!g_seen.head) fatal("out of memory");
    }
    for (int k = 0; k < ng; k++)
        for (uint32_t e = g_seen.head[(h[k] + (uint64_t)k) & (g_seen.nhead - 1)]; e; e = g_seen.next[e])
            if (cells_apart(g_seen.b[e / (uint32_t)ng], c, d) <= d) { (*near)++; return false; }
    if (g_seen.n + 2 > g_seen.cap) {
        g_seen.cap = g_seen.cap ? 2 * g_seen.cap : 1024;
        g_seen.b = xrealloc(g_seen.b, g_seen.cap * sizeof *g_seen.b);
        g_seen.next = xrealloc(g_seen.next, g_seen.cap * (size_t)ng * sizeof *g_seen.next);
        if (!g_seen.n) g_seen.n = 1;            /* entry 0 means none */
    }
    memcpy(g_seen.b[g_seen.n], c, sizeof c);
    for (int k = 0; k < ng; k++) {
        const uint32_t e = (uint32_t)(g_seen.n * (size_t)ng) + (uint32_t)k;
        uint32_t *hd = &g_seen.head[(h[k] + (uint64_t)k) & (g_seen.nhead - 1)];
        g_seen.next[e] = *hd; *hd = e;
    }
    g_seen.n++;
    return true;
}

static void write_board(FILE *f, const char *id, int score, const int16_t *g) {
    int pos[NC], rot[NC];
    for (int p = 0; p < NC; p++) { pos[p] = NO_CELL; rot[p] = 0; }
    for (int x = 0; x < NC; x++) if (g[x] >= 0) { pos[g[x] >> 2] = x; rot[g[x] >> 2] = g[x] & 3; }
    fprintf(f, "%s, %d", id, score);
    for (int p = 0; p < NC; p++) fprintf(f, ", %d", pos[p]);
    for (int p = 0; p < NC; p++) fprintf(f, ", %d", rot[p]);
    fputc('\n', f);
}

typedef struct { Cand c; char *id; uint64_t seq; } TopRow;
static TopRow *g_top;
static size_t  g_ntop, g_captop;

static int top_cmp(const void *pa, const void *pb) {
    const TopRow *a = pa, *b = pb;
    const int64_t x = key_of(&a->c), y = key_of(&b->c);
    return x != y ? (x < y ? -1 : 1) : (a->seq > b->seq) - (a->seq < b->seq);
}
static void top_trim(void) {
    qsort(g_top, g_ntop, sizeof *g_top, top_cmp);
    while (g_ntop > (size_t)o_top) free(g_top[--g_ntop].id);
}
static void top_add(const Cand *c, const char *id, uint64_t seq) {
    if (!o_top) return;
    if (g_ntop == g_captop) {
        if (g_captop) top_trim();
        if (2 * g_ntop >= g_captop) {
            g_captop = g_captop ? 2 * g_captop : 2 * (size_t)o_top + 64;
            g_top = xrealloc(g_top, g_captop * sizeof *g_top);
        }
    }
    g_top[g_ntop++] = (TopRow){ *c, strdup(id), seq };
}

static struct {
    uint64_t rows, bad, repeat, noclue, lifted, liftedb, unstarted;
    uint64_t searched, written, twins, twin_rows, exact, near, over, found;
    uint64_t steps, tries, blocks, full, gain, twin_win, twin_tie, swaps, checked, proven, cgain;
    double   sec, bsec, fsec;
    uint64_t hist[NC + 1], hist0[NC + 1];
    uint64_t groups, joined;
    uint64_t freed;                             /* --holes: pieces */
    uint64_t sum0, sum1;
    double   sumc;
    int64_t  best_key;
    int      best_empty, best_close;
    char     best_id[400];
} g_st;

/* A line for the user when a new board is a special one: each kind once per run. */
static void congratulate(const Input *in, const Cand *c, const char *id) {
    static bool said[4];
    if (!memcmp(in->kept ? in->kept : in->g, c->g, sizeof c->g)) return;
    int inner = 0;                              /* matches between inner cells */
    for (int x = PUZZLE_SIDE + 1; x < NC - PUZZLE_SIDE - 1; x++) {
        const int row = x / PUZZLE_SIDE, col = x % PUZZLE_SIDE;
        if (col == 0 || col == PUZZLE_SIDE - 1 || c->g[x] < 0) continue;
        for (int d = 0; d < 2; d++) {
            const int y = cell_at(x, d);
            if ((d ? col : row) == PUZZLE_SIDE - 2 || c->g[y] < 0) continue;
            inner += g_side[c->g[x]][d] == g_side[c->g[y]][d ^ 2];
        }
    }
    if (inner == 364 && !said[0]) {
        said[0] = true;
        printf("*** Congratulations! Full inner board: all 196 inner pieces placed (%s) ***\n", id);
    }
    if (c->score >= 466 && !said[1]) {
        said[1] = true;
        printf("*** Congratulations! High score: %d of 480 (%s) ***\n", c->score, id);
    }
    if (c->empty <= 5 && !c->breaks && !said[2]) {
        said[2] = true;
        printf("*** Congratulations! Nearly full board: %d empty and no breaks (%s) ***\n", c->empty, id);
    }
    if (c->score == 480 && !said[3]) {
        said[3] = true;
        printf("*** Congratulations! Full solution: 256 pieces, score 480 (%s) ***\n", id);
    }
}

static void emit(const Input *in, const Cand *c, const char *tag) {
    char why[128], id[400];
    if (!board_ok(c->g, o_breaks, why, sizeof why))
        fatal("internal error on line %" PRIu64 ": a board to be written is not legal (%s)", in->line, why);
    if (o_max_empty >= 0 && c->empty > o_max_empty) { g_st.over++; return; }
    if (!is_new(c->g, &g_st.exact, &g_st.near)) return;
    snprintf(id, sizeof id, "%s_%" PRIu64 "%s", in->id, in->line, tag);
    write_board(g_out, id, c->score, c->g);
    congratulate(in, c, id);
    top_add(c, id, g_st.written);
    g_st.written++;
    g_st.hist[c->empty]++;
    if (g_st.written == 1 || key_of(c) < g_st.best_key) {
        g_st.best_key = key_of(c);
        g_st.best_empty = c->empty; g_st.best_close = c->close;
        snprintf(g_st.best_id, sizeof g_st.best_id, "%s", id);
    }
}

static void finish_board(size_t i) {
    const Input *in = &g_in[i];
    Result *R = &g_res[i];
    merge_copies(i);
    if (!R->started) { g_st.unstarted++; return; }
    const Count k0 = in->was;
    char tag[64];
    const uint64_t w0 = g_st.written;
    for (int k = 0; k < R->nbest; k++) {
        snprintf(tag, sizeof tag, "f%d_%d", R->best[k].empty, k + 1);
        emit(in, &R->best[k], tag);
    }
    const Cand *b = &R->best[0], *tb = NULL;    /* the best fill, the best twin's */
    for (int k = 0; k < R->ntwin; k++) {
        const Src *s = &R->twin[k];
        if (s->l.n) {
            const Cand *c = &s->l.c[0];
            if (!tb || key_of(c) < key_of(tb)) tb = c;
            snprintf(tag, sizeof tag, "t%c%dw%d_%d_%d", SIDE_NAME[s->side], s->start, s->W, c->empty, k + 1);
            const uint64_t before = g_st.written;
            emit(in, c, tag);
            g_st.twin_rows += g_st.written - before;
        }
        if (g_tout) {
            char id[400];
            snprintf(id, sizeof id, "%s_%" PRIu64 "t%c%dw%d_%d", in->id, in->line, SIDE_NAME[s->side],
                     s->start, s->W, k + 1);
            write_board(g_tout, id, count_board(s->g).score, s->g);
        }
    }
    printf("[board] line=%" PRIu64 " id=%s empty=%d->%d", in->line, in->id, k0.empty, b->empty);
    if (o_nholes) printf(" freed=%d", in->freed);
    if (o_breaks) printf(" breaks=%d->%d", k0.breaks, b->breaks);
    int joined;
    const int groups = hole_groups(b->g, &joined);
    printf(" groups=%d joined=%d", groups, joined);
    printf(" close=%d ties=%d tries=%" PRIu64 " swaps=%d", b->close, R->nbest, R->fs.tries, R->nswap);
    if (o_twins) {
        printf(" blocks=%d/%d starts=%" PRIu64 " combos=%.2g twins=%d", R->nfull, R->nblock, R->starts,
               (double)R->nodes, R->ntwin);
        if (R->found > (uint64_t)R->ntwin) printf("(of %" PRIu64 ")", R->found);
        if (tb) printf(" twin_empty=%d twin_close=%d", tb->empty, tb->close);
    }
    if (R->gs.groups) printf(" checked=%" PRIu64 "/%" PRIu64, R->gs.full, R->gs.groups);
    printf(" written=%" PRIu64 " sec=%.1f\n", g_st.written - w0, R->sec);
    g_st.checked += R->gs.groups > 0; g_st.proven += R->gs.groups && R->gs.full == R->gs.groups;
    g_st.cgain += R->gs.gains;
    g_st.searched++;
    if (tb) {
        const int64_t x = cand_key(tb->empty, tb->breaks, 0), y = cand_key(b->empty, b->breaks, 0);
        g_st.twin_win += x < y;
        g_st.twin_tie += x == y;
        if (key_of(tb) < key_of(b)) b = tb;
    }
    g_st.hist0[b->empty]++;
    g_st.groups += (uint64_t)hole_groups(b->g, &joined); g_st.joined += (uint64_t)joined;
    g_st.sum0 += (uint64_t)k0.empty; g_st.sum1 += (uint64_t)b->empty; g_st.sumc += b->close;
    g_st.gain += b->empty < k0.empty;
    g_st.freed += (uint64_t)in->freed;
    g_st.twins += (uint64_t)R->ntwin; g_st.found += R->found;
    g_st.steps += R->fs.steps; g_st.tries += R->fs.tries; g_st.fsec += R->fs.sec;
    g_st.blocks += (uint64_t)R->nblock; g_st.full += (uint64_t)R->nfull;
    g_st.swaps += (uint64_t)R->nswap;
    g_st.sec += R->sec; g_st.bsec += R->bsec;
    fflush(g_out); if (g_tout) fflush(g_tout);
    fflush(stdout);
    free(R->best); R->best = NULL;
    for (int k = 0; k < R->ntwin; k++) src_free(&R->twin[k]);
    free(R->twin); R->twin = NULL;
}

/* -- Input -------------------------------------------------------------------- */

static long arg_int(const char *flag, const char *s, long lo, long hi) {
    char *e;
    errno = 0;
    const long v = strtol(s, &e, 10);
    if (errno || e == s || *e || v < lo || v > hi) fatal("%s expects an integer in %ld..%ld, got '%s'", flag, lo, hi, s);
    return v;
}

static int split(char *s, char **f, int max) {
    int n = 0;
    for (char *p = s; ; p++) {
        while (*p == ' ' || *p == '\t') p++;
        char *a = p;
        while (*p && *p != ',' && *p != '\n' && *p != '\r') p++;
        char *z = p;
        const char c = *p;
        while (z > a && (z[-1] == ' ' || z[-1] == '\t')) z--;
        *z = '\0';
        if (n < max) f[n] = a;
        n++;
        if (c != ',') return n;
    }
}

static const char *parse_board(char **f, int n, int16_t *g) {
    if (n < 2 * NC) return "fewer than 512 fields";
    if (n > RF_FIELDS) return "more fields than any board row";
    char **pos = f + n - 2 * NC, **rot = pos + NC;
    for (int x = 0; x < NC; x++) g[x] = -1;
    for (int p = 0; p < NC; p++) {
        char *e1, *e2;
        const long v = strtol(pos[p], &e1, 10), r = strtol(rot[p], &e2, 10);
        if (e1 == pos[p] || *e1 || e2 == rot[p] || *e2) return "a field is not a number";
        if (v == NO_CELL) continue;
        if (v < 0 || v >= NC) return "a cell outside 0..255";
        if (r < 0 || r > 3) return "a rotation outside 0..3";
        if (g[v] >= 0) return "two pieces on one cell";
        if (!seats(p * 4 + (int)r, (int)v)) return "a piece whose grey side does not face the frame";
        g[v] = (int16_t)(p * 4 + r);
    }
    return NULL;
}

/* The orientation whose clues the board holds; -1 = none of them. */
static int clue_orient(const int16_t *g, uint32_t mask) {
    int best = -1, most = 0;
    for (int o = 0; o < 4; o++) {
        int n = 0;
        for (int k = 0; k < CLUE_N; k++) {
            const ClueCell *cc = &g_clue[o][k];
            if (mask & (k ? CLUE_CORNERS : CLUE_CENTER))
                n += g[cc->row * PUZZLE_SIDE + cc->col] == cc->piece * 4 + cc->spin;
        }
        if (n > most) { most = n; best = o; }
    }
    return best;
}

/* Lifts pieces, the one with the most breaks first (under --holes_only one in
   the holes, if any), until at most --breaks are left. A clue piece on its cell
   stays. */
static int lift_breaks(int16_t *g, const Clues *q) {
    int n = 0;
    while (count_board(g).breaks > o_breaks) {
        int at = -1, most = 0;
        for (int x = 0; x < NC; x++) {
            if (g[x] < 0 || g[x] == clue_cell(q, x)) continue;
            int m = 0;
            for (int d = 0; d < 4; d++) {
                const int y = cell_at(x, d);
                m += y >= 0 && g[y] >= 0 && g_side[g[x]][d] != g_side[g[y]][d ^ 2];
            }
            if (m && o_holes_only && o_hole[x]) m += 4;
            if (m > most) { most = m; at = x; }
        }
        if (at < 0) break;
        g[at] = -1;
        n++;
    }
    return n;
}

/* One --holes argument: top:K, bottom:K, left:K, right:K, box:R0-R1,C0-C1 or a
   file of 256 numbers 0/1, row 0 (the bottom) first, '#' and '%' comments: the
   masks of the other Stage C tools (data/holes_*.csv). */
static void add_holes(const char *arg) {
    static const char *const side[4] = { "top:", "bottom:", "left:", "right:" };
    if (o_nholes == (int)(sizeof o_holes / sizeof *o_holes))
        fatal("--holes: at most %d times", o_nholes);
    o_holes[o_nholes++] = arg;
    int r0 = 0, r1 = PUZZLE_SIDE - 1, c0 = 0, c1 = PUZZLE_SIDE - 1, k = 0;
    while (k < 4 && strncmp(arg, side[k], strlen(side[k]))) k++;
    if (k < 4) {
        const int n = (int)arg_int("--holes SIDE:K", arg + strlen(side[k]), 1, PUZZLE_SIDE);
        if (k == 0) r0 = PUZZLE_SIDE - n; else if (k == 1) r1 = n - 1;
        else if (k == 2) c1 = n - 1;      else c0 = PUZZLE_SIDE - n;
    } else if (!strncmp(arg, "box:", 4)) {
        int end = 0;
        if (sscanf(arg + 4, "%d-%d,%d-%d%n", &r0, &r1, &c0, &c1, &end) != 4 || arg[4 + end] ||
            r0 < 0 || r1 < r0 || r1 >= PUZZLE_SIDE || c0 < 0 || c1 < c0 || c1 >= PUZZLE_SIDE)
            fatal("--holes %s: want box:R0-R1,C0-C1, rows and columns in 0..15", arg);
    } else {
        FILE *f = fopen(arg, "r");
        if (!f) fatal("--holes %s: not top:K, bottom:K, left:K, right:K, box:R0-R1,C0-C1 or a readable "
                      "mask file (%s)", arg, strerror(errno));
        int n = 0, ones = 0;
        for (int c; (c = fgetc(f)) != EOF; ) {
            if (c == '#' || c == '%') { while (c != '\n' && c != EOF) c = fgetc(f); continue; }
            if (strchr(", \t\r\n", c)) continue;
            const int next = fgetc(f);          /* one digit a number */
            if ((c != '0' && c != '1') || (next != EOF && !strchr(", \t\r\n#%", next)))
                fatal("--holes %s: value %d is not 0 or 1", arg, n + 1);
            if (next != EOF) ungetc(next, f);
            if (n < NC && c == '1') { o_hole[n] = true; ones++; }
            n++;
        }
        fclose(f);
        if (n != NC) fatal("--holes %s: %d values, not 256", arg, n);
        if (!ones) fatal("--holes %s: the mask frees no cell", arg);
        return;
    }
    for (int r = r0; r <= r1; r++) for (int c = c0; c <= c1; c++) o_hole[r * PUZZLE_SIDE + c] = true;
}

static void read_boards(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) fatal("cannot open %s: %s", path, strerror(errno));
    char *line = NULL, *fld[RF_FIELDS];
    size_t lcap = 0, cap = 0;
    uint64_t lno = 0, rec = 0, centre = 0;
    while (getline(&line, &lcap, f) > 0) {
        lno++;
        const char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == '%' || *s == '\n' || *s == '\r' || !*s) continue;
        if (rec++ < o_start) continue;
        if (o_num && rec > o_start + o_num) break;
        g_st.rows++;
        Input in;
        memset(&in, 0, sizeof in);
        const int n = split(line, fld, RF_FIELDS);
        const char *why = parse_board(fld, n, in.g);
        if (why) {
            printf("[reflow] line %" PRIu64 ": not a board (%s); skipped\n", lno, why);
            g_st.bad++;
            continue;
        }
        in.line = lno;
        centre += clue_orient(in.g, CLUE_CENTER) >= 0;
        in.orient = g_clue_mask ? clue_orient(in.g, g_clue_mask) : -1;
        Clues q;
        clues_of(in.orient, &q);
        bool ok = !g_clue_mask || in.orient >= 0;
        for (int x = 0; x < NC && ok; x++)      /* no clue piece or cell used otherwise */
            if (in.g[x] >= 0 && !o_hole[x]) {
                const int need = clue_cell(&q, x);
                ok = need >= 0 ? in.g[x] == need : !clue_piece(&q, in.g[x] >> 2);
            }
        if (!ok) { g_st.noclue++; continue; }
        in.lifted = lift_breaks(in.g, &q);
        if (count_board(in.g).breaks > o_breaks) { g_st.noclue++; continue; }
        in.was = count_board(in.g);
        if (o_nholes) {                         /* a clue piece on its cell stays */
            in.kept = xmalloc(sizeof in.g);
            memcpy(in.kept, in.g, sizeof in.g);
            for (int x = 0; x < NC; x++) {
                if (!o_hole[x] || in.g[x] < 0 || in.g[x] == clue_cell(&q, x)) continue;
                in.g[x] = -1;
                in.freed++;
            }
        }
        if (in.lifted) { g_st.liftedb++; g_st.lifted += (uint64_t)in.lifted; }
        in.key = canon_key(in.g);
        if (!set_add(&g_inputs, in.key) && o_dedup >= 0) { g_st.repeat++; free(in.kept); continue; }
        in.id = strdup(n > 2 * NC && *fld[0] ? fld[0] : "board");
        if (g_nin == cap) { cap = cap ? 2 * cap : 256; g_in = xrealloc(g_in, cap * sizeof *g_in); }
        g_in[g_nin++] = in;
    }
    free(line);
    fclose(f);
    if (!g_clue_mask && centre && centre * 10 >= g_st.rows * 9)
        printf("[hint] %" PRIu64 " of %" PRIu64 " boards hold the centre clue; without --clue_center its "
               "piece may move\n", centre, g_st.rows);
}

/* -- Command line -------------------------------------------------------------- */

static void usage(const char *a0) {
    printf(
        "Usage: %s seed.txt boards.csv output.csv [options]\n\n"
        "Places as many pieces as it can with no breaks on partial boards, and writes\n"
        "several different boards per input, twins with another core among them.\n\n"
        "Which pieces are free\n"
        "  --holes SPEC        free the pieces of these cells too: a 16x16 0/1 mask file\n"
        "                      (first data line = row 0, data/holes_*.csv), top:K,\n"
        "                      bottom:K, left:K, right:K (K rows or columns) or\n"
        "                      box:R0-R1,C0-C1. Repeat it to free more cells. For a new\n"
        "                      core: --holes top:6 --core 3\n"
        "  --holes_only        no other piece moves (but those with breaks): no --halo,\n"
        "                      core swaps, twins or --check_columns\n"
        "  --halo N            also reopen the N layers of placed cells around the empty\n"
        "                      ones (default 2; small regions grow by themselves)\n"
        "Search\n"
        "  --time_limit S      seconds per board and copy (default 30; auto = share\n"
        "                      --wall_time equally over the boards)\n"
        "  --nodes N           counted work per board instead of time: same output on any\n"
        "                      machine and thread count (about 5e7 a second)\n"
        "  --copies K          independent searches per board, twin groups dealt among them\n"
        "                      (default: threads / boards, at least 1)\n"
        "  --breaks N          allow up to N breaks a board where they place more pieces\n"
        "                      (default 0)\n"
        "  --no_swaps          do not start tries from small core swaps\n"
        "  --join_holes X      an edge that two empty cells share (or one has on the\n"
        "                      frame) counts as X empty cells less, 0..0.4: more empty\n"
        "                      cells, joined (default 0 = off)\n"
        "  --check_columns N   last, lift every group of 1..N whole columns or rows of\n"
        "                      the best board and search all ways to place one more\n"
        "                      piece (default 3, at most 4; 0 = off, the default with\n"
        "                      --columns: it scatters the empty cells)\n"
        "Sliding windows of whole columns, instead of the small windows\n"
        "  --columns [a,b,..]  slide a window across the columns; each time, refill them\n"
        "                      from their side of the board, all ways searched; the empty\n"
        "                      cells of a column stay one run. With a list, only windows\n"
        "                      starting at those columns (rows for the sides l and r)\n"
        "  --strip_width LIST  columns of a window, 1..8 (default 2,3,4)\n"
        "  --sides auto|LIST   sides the columns grow from, b,l,t,r: each sweep takes one at\n"
        "                      random (default auto = b,t when the empty region is wider\n"
        "                      than high, else l,r)\n"
        "Twins (the same board with a different core)\n"
        "  --no_twins          fill only\n"
        "  --twin_columns LIST re-tile groups of so many neighbouring columns (rows, from\n"
        "                      the left and right sides) with no hole, 1..16 (default\n"
        "                      4 to 12)\n"
        "  --sides auto|LIST   sides the groups start from: b,l,t,r (default auto = all)\n"
        "  --core D            a twin changes a cell at least D steps from every empty\n"
        "                      cell (default 1 = any change)\n"
        "  --max_twins N       twins kept and filled per board and copy (default:\n"
        "                      4 per second of --time_limit, at least 20)\n"
        "  --twins_out FILE    also write the twins unfilled\n"
        "Output\n"
        "  --ties N            fills written per board (default 4)\n"
        "  --min_diff D        cells in which they differ, at least (default 4)\n"
        "  --max_empty N       write only boards with at most N empty cells (default: all)\n"
        "  --top N             also write the best N boards, best first, to\n"
        "                      <output>_top.csv\n"
        "  --dedup_diff D      drop a board at most D cells from one written (default 2;\n"
        "                      0 = exact repeats only, -1 = keep everything)\n"
        "Common\n"
        "  --clue_center       keep the centre clue on its cell\n"
        "  --clue_corners      ... and the four corner clues\n"
        "  --start_row R       first data row read (default 0)\n"
        "  --num_rows N        data rows read (default 0 = all)\n"
        "  --threads N         (default: all cores)\n"
        "  --wall_time S       stop the run after S seconds (default 0 = never)\n"
        "  --rng_seed S        (default 1)\n"
        "  --print_cmd         print the full command first\n"
        "  --verbose           one line per twin group searched\n", a0);
}

static void print_sides(void) {
    if (!*o_sides) printf("auto");
    for (int k = 0; o_sides[k]; k++) printf("%s%c", k ? "," : "", o_sides[k]);
}

static void print_cmd(const char *a0, const char *seed, const char *in, const char *out) {
    printf("[cmd] %s %s %s %s", a0, seed, in, out);
    if (o_nodes)          printf(" --nodes %" PRIu64, o_nodes);
    else if (o_time_auto) printf(" --time_limit auto");
    else                  printf(" --time_limit %g", o_time);
    for (int k = 0; k < o_nholes; k++) printf(" --holes %s", o_holes[k]);
    if (o_holes_only) printf(" --holes_only");
    printf(" --copies %d --breaks %d --halo %d", o_copies, o_breaks, o_halo);
    if (!o_swaps) printf(" --no_swaps");
    if (o_join) printf(" --join_holes %g", o_join / 100.0);
    if (o_slide) {
        printf(" --columns");
        for (int k = 0; k < o_nstarts; k++) printf("%c%d", k ? ',' : ' ', o_starts[k]);
        printf(" --strip_width");
        for (int k = 0; k < o_nstrip; k++) printf("%c%d", k ? ',' : ' ', o_strip[k]);
    }
    if (o_twins || o_slide) {
        printf(" --sides ");
        print_sides();
    }
    printf(" --check_columns %d", o_check);
    if (!o_twins) printf(" --no_twins");
    else {
        printf(" --twin_columns ");
        for (int k = 0; k < o_nwidths; k++) printf("%s%d", k ? "," : "", o_widths[k]);
        printf(" --core %d --max_twins %d", o_core, o_max_twins);
        if (o_twins_out) printf(" --twins_out %s", o_twins_out);
    }
    printf(" --ties %d --min_diff %d", o_ties, o_min_diff);
    if (o_max_empty >= 0) printf(" --max_empty %d", o_max_empty);
    if (o_top)            printf(" --top %d", o_top);
    printf(" --dedup_diff %d", o_dedup);
    if (g_clue_mask & CLUE_CENTER)  printf(" --clue_center");
    if (g_clue_mask & CLUE_CORNERS) printf(" --clue_corners");
    if (o_start) printf(" --start_row %" PRIu64, o_start);
    if (o_num)   printf(" --num_rows %" PRIu64, o_num);
    printf(" --threads %d", g_nthreads);
    if (o_wall > 0) printf(" --wall_time %g", o_wall);
    printf(" --rng_seed %" PRIu64, o_seed);
    if (g_print_cmd) printf(" --print_cmd");
    if (g_verbose)   printf(" --verbose");
    printf("\n");
}

static int arg_list(const char *flag, const char *s, long lo, long hi, int *out, int most) {
    char buf[256];
    int n = 0;
    snprintf(buf, sizeof buf, "%s", s);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        if (n == most) fatal("%s takes at most %d numbers", flag, most);
        out[n++] = (int)arg_int(flag, t, lo, hi);
    }
    if (!n) fatal("%s needs at least one number", flag);
    return n;
}
static uint64_t arg_u64(const char *flag, const char *s) {
    unsigned long long v;
    if (!parse_u64_token(s, &v)) fatal("%s expects a non-negative integer, got '%s'", flag, s);
    return (uint64_t)v;
}

static void top_path(const char *out_path, char *path, size_t n) {
    const char *dot = strrchr(out_path, '.'), *slash = strrchr(out_path, '/');
    const int stem = dot && (!slash || dot > slash) ? (int)(dot - out_path) : (int)strlen(out_path);
    snprintf(path, n, "%.*s_top%s", stem, out_path, out_path + stem);
}

static void write_top(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) fatal("cannot open %s: %s", path, strerror(errno));
    top_trim();
    for (size_t k = 0; k < g_ntop; k++) write_board(f, g_top[k].id, g_top[k].c.score, g_top[k].c.g);
    if (fclose(f) != 0) fatal("writing %s failed", path);
}

int main(int argc, char **argv) {
    if (argc < 4) { usage(argv[0]); return 1; }
    const char *seed_path = argv[1], *in_path = argv[2], *out_path = argv[3];
    for (int i = 4; i < argc; i++) {
        const bool v = i + 1 < argc;
        if (!strcmp(argv[i], "--time_limit") && v) {
            o_time_auto = !strcmp(argv[++i], "auto");
            if (!o_time_auto) {
                char *e;
                o_time = strtod(argv[i], &e);
                if (e == argv[i] || *e || o_time <= 0)
                    fatal("--time_limit expects seconds or auto, got '%s'", argv[i]);
            }
        }
        else if (!strcmp(argv[i], "--nodes") && v)      o_nodes = arg_u64("--nodes", argv[++i]);
        else if (!strcmp(argv[i], "--copies") && v)     o_copies = (int)arg_int("--copies", argv[++i], 1, 4096);
        else if (!strcmp(argv[i], "--breaks") && v)     o_breaks = (int)arg_int("--breaks", argv[++i], 0, 480);
        else if (!strcmp(argv[i], "--halo") && v)       o_halo = (int)arg_int("--halo", argv[++i], 0, 30);
        else if (!strcmp(argv[i], "--holes") && v)      add_holes(argv[++i]);
        else if (!strcmp(argv[i], "--holes_only"))      o_holes_only = true;
        else if (!strcmp(argv[i], "--no_swaps"))        o_swaps = false;
        else if (!strcmp(argv[i], "--no_twins"))        o_twins = false;
        else if (!strcmp(argv[i], "--twin_columns") && v)
            o_nwidths = arg_list("--twin_columns", argv[++i], 1, PUZZLE_SIDE, o_widths, 16);
        else if (!strcmp(argv[i], "--columns")) {
            o_slide = true;
            if (v && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                o_nstarts = arg_list("--columns", argv[++i], 0, PUZZLE_SIDE - 1, o_starts, 64);
        }
        else if (!strcmp(argv[i], "--strip_width") && v)
            o_nstrip = arg_list("--strip_width", argv[++i], 1, SL_MAX_W, o_strip, SL_MAX_W);
        else if (!strcmp(argv[i], "--join_holes") && v) {
            char *e;
            const double x = strtod(argv[++i], &e);
            if (e == argv[i] || *e || !(x >= 0 && x <= 0.4)) fatal("--join_holes expects 0..0.4, got '%s'", argv[i]);
            o_join = (int)(100 * x + 0.5);
        }
        else if (!strcmp(argv[i], "--sides") && v) {
            const char *s = argv[++i];
            o_sides[0] = '\0';
            if (strcmp(s, "auto") != 0) {
                size_t n = 0;
                for (; *s; s++) {
                    if (*s == ',') continue;
                    if (!strchr("bltr", *s) || n == 4) fatal("--sides expects auto or a list of b,l,t,r");
                    if (!strchr(o_sides, *s)) { o_sides[n++] = *s; o_sides[n] = '\0'; }
                }
                if (!n) fatal("--sides expects auto or a list of b,l,t,r");
            }
        }
        else if (!strcmp(argv[i], "--check_columns") && v) o_check = (int)arg_int("--check_columns", argv[++i], 0, 4);
        else if (!strcmp(argv[i], "--core") && v)       o_core = (int)arg_int("--core", argv[++i], 1, 30);
        else if (!strcmp(argv[i], "--max_twins") && v)  o_max_twins = (int)arg_int("--max_twins", argv[++i], 1, 1000000);
        else if (!strcmp(argv[i], "--twins_out") && v)  o_twins_out = argv[++i];
        else if (!strcmp(argv[i], "--ties") && v)       o_ties = (int)arg_int("--ties", argv[++i], 1, 10000);
        else if (!strcmp(argv[i], "--min_diff") && v)   o_min_diff = (int)arg_int("--min_diff", argv[++i], 1, NC);
        else if (!strcmp(argv[i], "--max_empty") && v)  o_max_empty = (int)arg_int("--max_empty", argv[++i], 0, NC);
        else if (!strcmp(argv[i], "--top") && v)        o_top = (int)arg_int("--top", argv[++i], 1, 10000000);
        else if (!strcmp(argv[i], "--dedup_diff") && v) o_dedup = (int)arg_int("--dedup_diff", argv[++i], -1, 16);
        else if (!strcmp(argv[i], "--clue_center"))     g_clue_mask |= CLUE_CENTER;
        else if (!strcmp(argv[i], "--clue_corners"))    g_clue_mask |= CLUE_CENTER | CLUE_CORNERS;
        else if (!strcmp(argv[i], "--start_row") && v)  o_start = arg_u64("--start_row", argv[++i]);
        else if (!strcmp(argv[i], "--num_rows") && v)   o_num = arg_u64("--num_rows", argv[++i]);
        else if (!strcmp(argv[i], "--threads") && v)    g_nthreads = (int)arg_int("--threads", argv[++i], 1, 4096);
        else if (!strcmp(argv[i], "--wall_time") && v)  o_wall = atof(argv[++i]);
        else if (!strcmp(argv[i], "--rng_seed") && v)   o_seed = arg_u64("--rng_seed", argv[++i]);
        else if (!strcmp(argv[i], "--print_cmd"))       g_print_cmd = true;
        else if (!strcmp(argv[i], "--verbose"))         g_verbose = true;
        else { fprintf(stderr, "Unknown argument: %s\n", argv[i]); usage(argv[0]); return 1; }
    }
    char top_file[PATH_MAX] = "";
    if (o_top) top_path(out_path, top_file, sizeof top_file);
    struct stat si, so;
    for (int k = 0; k < 3; k++) {
        const char *f = k == 0 ? out_path : k == 1 ? o_twins_out : *top_file ? top_file : NULL;
        if (f && stat(in_path, &si) == 0 && stat(f, &so) == 0 && si.st_dev == so.st_dev && si.st_ino == so.st_ino)
            fatal("%s is the input file: write to another one", f);
    }
    if (o_time_auto && o_wall <= 0) fatal("--time_limit auto shares --wall_time: give that too");
    if (o_holes_only) {
        if (!o_nholes) fatal("--holes_only needs --holes");
        if (o_slide) fatal("--columns moves whole columns: leave --holes_only out");
        if (o_twins_out) fatal("--holes_only searches no twins: leave --twins_out out");
        o_halo = o_check = 0;
        o_swaps = o_twins = false;
    }
    if (o_check < 0) o_check = o_slide ? 0 : 3;
    if (o_slide && o_breaks) fatal("--columns places pieces without breaks: leave --breaks out");
    if (o_slide && o_join) fatal("--join_holes is for the small windows; with --columns use --sides b,t");
    if (o_join && o_breaks) fatal("--join_holes places pieces without breaks: leave --breaks out");
    if (o_twins_out && !o_twins) fatal("--twins_out needs the twins (--no_twins given)");
    if (g_nthreads <= 0) g_nthreads = omp_get_max_threads();
    omp_set_num_threads(g_nthreads);
    g_t0 = omp_get_wtime();
    if (o_wall > 0) g_deadline = g_t0 + o_wall;
    load_seed_and_catalog(seed_path);
    build_sides();
    if (o_slide) sl_build();
    read_boards(in_path);
    if (!o_copies) o_copies = o_nodes || !g_nin || (size_t)g_nthreads <= g_nin ? 1 : (int)((size_t)g_nthreads / g_nin);
    if (o_nodes) o_time = (double)o_nodes / RF_WORK_SEC;
    else if (o_time_auto) {
        const double runs = ceil((double)(g_nin ? g_nin : 1) * o_copies / g_nthreads);
        o_time = fmax(o_wall * 0.98 / runs, 0.1);
    }
    if (!o_max_twins) o_max_twins = (int)fmin(1e6, fmax(20.0, 4 * o_time));
    if (g_print_cmd) print_cmd(argv[0], seed_path, in_path, out_path);
    printf("[cfg] boards=%zu copies=%d threads=%d ", g_nin, o_copies, g_nthreads);
    if (o_nodes) printf("nodes=%" PRIu64, o_nodes); else printf("time_limit=%g", o_time);
    printf(" breaks=%d halo=%d swaps=%s ties=%d min_diff=%d rng_seed=%" PRIu64 "\n", o_breaks, o_halo,
           o_swaps && !o_breaks ? "on" : "off", o_ties, o_min_diff, o_seed);
    if (o_nholes) {
        int n = 0;
        for (int x = 0; x < NC; x++) n += o_hole[x];
        printf("[cfg] holes=");
        for (int k = 0; k < o_nholes; k++) printf("%s%s", k ? " + " : "", o_holes[k]);
        printf(" (%d cells); %s\n", n, o_holes_only ? "no other piece moves" : "other pieces may move too");
    }
    if (o_slide) {
        printf("[cfg] sliding windows: strip_width=");
        for (int k = 0; k < o_nstrip; k++) printf("%s%d", k ? "," : "", o_strip[k]);
        printf(" sides=");
        print_sides();
        printf("\n");
    }
    if (o_join) printf("[cfg] join_holes=%g\n", o_join / 100.0);
    if (o_twins) {
        printf("[cfg] twins: columns=");
        for (int k = 0; k < o_nwidths; k++) printf("%s%d", k ? "," : "", o_widths[k]);
        printf(" sides=%s core=%d max_twins=%d\n", *o_sides ? o_sides : "auto", o_core, o_max_twins);
    }
    if (g_nin)
        printf("[cfg] about %.1f h for the whole file\n",
               ceil((double)g_nin * o_copies / g_nthreads) * o_time / 3600.0);
    fflush(stdout);
    g_out = fopen(out_path, "w");
    if (!g_out) fatal("cannot open %s: %s", out_path, strerror(errno));
    if (o_twins_out && !(g_tout = fopen(o_twins_out, "w")))
        fatal("cannot open %s: %s", o_twins_out, strerror(errno));
    signal(SIGINT, handle_stop); signal(SIGTERM, handle_stop);

    g_st.best_empty = NC + 1;
    g_res = calloc(g_nin ? g_nin : 1, sizeof *g_res);
    g_part = calloc(g_nin * (size_t)o_copies + 1, sizeof *g_part);
    if (!g_res || !g_part) fatal("out of memory");
    int *left = xmalloc((g_nin + 1) * sizeof *left);    /* copies still to come */
    for (size_t i = 0; i < g_nin; i++) left[i] = o_copies;
    size_t next = 0;                            /* first board not written yet */
    #pragma omp parallel
    {
        Work *W = xmalloc(sizeof *W);
        W->b.ent = NULL;
        W->b.cap = o_max_twins;
        W->b.keep = xmalloc((size_t)o_max_twins * sizeof *W->b.keep);
        #pragma omp for schedule(dynamic, 1)
        for (size_t u = 0; u < g_nin * (size_t)o_copies; u++) {
            const size_t i = u / (size_t)o_copies;
            if (!halted()) run_item(i, (int)(u % (size_t)o_copies), W);
            #pragma omp critical(report)
            {
                left[i]--;
                for (; next < g_nin && !left[next]; next++) finish_board(next);
            }
        }
        free(W->b.ent); free(W->b.keep); free(W);
    }
    free(left);
    if (fclose(g_out) != 0) fatal("writing %s failed", out_path);
    if (g_tout && fclose(g_tout) != 0) fatal("writing %s failed", o_twins_out);
    char man[PATH_MAX + 16];
    if (o_top) write_top(top_file);
    snprintf(man, sizeof man, "%s.outputs.txt", out_path);
    FILE *mf = fopen(man, "w");
    if (mf) {
        fprintf(mf, "%s\n", out_path);
        if (o_top) fprintf(mf, "%s\n", top_file);
        if (o_twins_out) fprintf(mf, "%s\n", o_twins_out);
        fclose(mf);
    }

    printf("[sum] input: %" PRIu64 " row(s), %zu board(s)", g_st.rows, g_nin);
    if (g_st.repeat) printf(", %" PRIu64 " repeated", g_st.repeat);
    if (g_st.bad)    printf(", %" PRIu64 " malformed", g_st.bad);
    if (g_st.noclue) printf(", %" PRIu64 " without the clues or with them misplaced", g_st.noclue);
    if (g_st.liftedb) printf("; %" PRIu64 " had more than %d break(s): %" PRIu64 " pieces lifted from them",
                             g_st.liftedb, o_breaks, g_st.lifted);
    printf("\n");
    if (g_st.searched) {
        const double n = (double)g_st.searched;
        printf("[sum] empty cells: %.1f -> %.2f per board (best of the board and its twins), closing score %.2f; %"
               PRIu64 " of %" PRIu64 " improved\n", (double)g_st.sum0 / n, (double)g_st.sum1 / n, g_st.sumc / n,
               g_st.gain, g_st.searched);
        if (o_nholes)
            printf("[sum] holes: %.1f pieces freed per board\n", (double)g_st.freed / n);
        printf("[sum] boards by empty cells:");
        for (int k = 0; k <= NC; k++) if (g_st.hist0[k]) printf(" %d:%" PRIu64, k, g_st.hist0[k]);
        printf("; %.1f groups of touching cells, %.1f shared edges per board\n", (double)g_st.groups / n,
               (double)g_st.joined / n);
        printf("[sum] fill: %" PRIu64 " tries, %.0f windows/s, %.1f swaps per board\n", g_st.tries,
               g_st.fsec > 0 ? (double)g_st.steps / g_st.fsec : 0.0, (double)g_st.swaps / n);
        if (o_twins)
            printf("[sum] twins: %" PRIu64 " found, %" PRIu64 " kept; %" PRIu64 " of %" PRIu64 " blocks searched "
                   "to the end; a twin beat its board on %" PRIu64 " and equalled it on %" PRIu64 " board(s)\n",
                   g_st.found, g_st.twins, g_st.full, g_st.blocks, g_st.twin_win, g_st.twin_tie);
        if (g_st.checked) {
            printf("[sum] check: on %" PRIu64 " of %" PRIu64 " board(s) no group of 1", g_st.proven, g_st.checked);
            if (o_check > 1) printf("-%d", o_check);
            printf(" whole columns or rows can hold one more piece; pieces gained by the check: %" PRIu64 "\n",
                   g_st.cgain);
        }
        printf("[sum] time: %.1f s per board", g_st.sec / n);
        if (o_twins && !o_nodes) printf(", %.1f of them in blocks", g_st.bsec / n);
        printf("\n");
    }
    printf("[sum] %" PRIu64 " board(s) written", g_st.written);
    if (g_st.twin_rows) printf(", %" PRIu64 " of them twins", g_st.twin_rows);
    if (g_st.exact || g_st.near) printf("; duplicates dropped: %" PRIu64 " exact, %" PRIu64 " within %d cells",
                                        g_st.exact, g_st.near, o_dedup);
    if (g_st.over) printf("; %" PRIu64 " over --max_empty", g_st.over);
    printf("\n");
    if (g_st.written)
        printf("[sum] best: %s, %d pieces, %d empty, closing score %d\n", g_st.best_id, NC - g_st.best_empty,
               g_st.best_empty, g_st.best_close);
    if (g_st.unstarted) printf("[sum] stopped early: %" PRIu64 " board(s) not searched\n", g_st.unstarted);
    printf("[sum] %s in %.1fs\n  outputs_txt = %s\n", out_path, omp_get_wtime() - g_t0, man);
    return 0;
}
