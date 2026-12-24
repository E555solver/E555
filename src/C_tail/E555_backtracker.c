/*
 * E555_backtracker.c -- Stage C exact / bounded-mismatch DFS tail solver.
 *
 * Reads a CSV of partial 16x16 boards (Stage B output, or its own output), fills
 * the empty cells of each by a constrained DFS, and writes the best board of
 * every record as a re-feedable CSV line.
 *
 * ALGORITHM
 *   - The DFS fills one cell at a time in --order: mrv (default, the most
 *     constrained cell), frontier, the static orders (rowmajor, spiral,
 *     spiralout, ...; --reverse flips them) or the side sweeps 2sides/4sides.
 *     A piece fits when its edges match the placed neighbours and grey (0)
 *     faces only the outside.
 *   - Forward checking (FcState): a (side, colour) orientation-bitset index
 *     keeps every empty cell's exact-fit domain, so MRV counts, candidate lists
 *     and the empty-domain cutoff are a few word operations.  Break candidates
 *     are classified by the same bitsets (break_class_masks), all orientations
 *     at once and already in (breaks, pid, spin) order.
 *   - Completion cuts (classic mode): an empty-domain bound, colour/type
 *     accounting and a Hall/deficiency matching bound (--hall; at the root by
 *     default; --closing_cut counts every break the open cells must take).
 *     --jump and the side sweeps defer a dead cell instead and run no
 *     completion cuts.
 *   - --breaks K: at most K broken internal edges in the finished board, input
 *     breaks included.  --break_mode chooses how they are spent: stuck (greedy
 *     dives, the default), any and lds (exhaustive iterative deepening: an
 *     exhausted level is a proof), ratchet (exact search between breaks; see
 *     run_ratchet()), schedule (breaks unlocking as the tail fills, branch and
 *     bound, restarts; see run_schedule(); resumable).
 *   - --clue_center/--clue_corners put the published hint pieces on their
 *     cells before the search (after --rotate, --holes and dedup), so they
 *     constrain it; a clue break counts as an input break.  The orientation is
 *     read off the board, else --clue_orient.  A board whose clue cell is taken,
 *     or whose clue piece sits elsewhere, is dropped and not written.
 *   - --holes auto repairs complete boards: holes around their breaks (plus
 *     donor pieces that fit them) refilled under the board's breaks minus one,
 *     exhaustively for small holes, by the ratchet for larger ones; see
 *     run_holes_auto().
 *   - --early_release N stops the exact search at the first break-free board
 *     with only the last N cells of --order open; the search above is unchanged.
 *   - --resume splits one exact search over many runs: each output row carries
 *     where its search stopped, and the next run goes on from there (format at
 *     "Resume identifier" below).
 *
 * OUTPUT
 *   - output.csv: one row per record, its best board (a completion when found,
 *     else the deepest partial), canonical config_id,score,pos[256],rot[256];
 *     with --resume the identifier is a third field.  The run ends with the
 *     score summary.
 *   - <output>.checkpoint.csv: crash recovery, a record's best board appended as
 *     it improves (at most every 10 s); removed on a clean finish.
 *   - stdout: one closing line per row ("row N/T id": outcome, score read ->
 *     written, depth), a progress line every ~30 s per running record;
 *     --verbose adds statistics and draws one example row.
 *   - --status, --best_n and the stop-band files are optional side outputs.
 *   - SIGINT/SIGTERM stop the searches as their time limit would (handle_stop).
 *
 * PARALLELISM (OpenMP)
 *   - With no more records than threads, all threads work on one record
 *     (search-parallel; --all_for_one forces it); otherwise one record per
 *     thread.  A record with all the threads shares out its dives, or the
 *     ratchet's candidates, among them.
 *   - The exact engines write the same output at any thread count.
 *
 * BUILD
 *   gcc -Wall -Wextra -O3 -march=native -fopenmp E555_backtracker.c -o E555_backtracker -lm
 *   -march matters: the break classification is popcount-heavy.  Self-checks,
 *   each about 10x slower: -DVERIFY_AVAIL (availability counters),
 *   -DVERIFY_INDEX (candidate enumeration), -DVERIFY_BREAKCOUNT (break counts
 *   against a per-candidate scan).
 *
 * RUN
 *   ./E555_backtracker seed.txt boards.csv output.csv [options]
 */

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#define E555_BUILD_TAG "backtracker-20261006"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <omp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* -- Board geometry ----------------------------------------------------------- */

#define PUZZLE_SIDE  16
#define NUM_PIECES   (PUZZLE_SIDE * PUZZLE_SIDE)
#define USED_WORDS   ((NUM_PIECES + 63) / 64)
#define MAX_SEQ_LEN  NUM_PIECES

/* -- Other constants ---------------------------------------------------------- */

#define MAX_COLOR     22
#define NUM_COLORS    (MAX_COLOR + 1)
#define EMPTY_PIECE   ((int16_t)-1)
#define CSV_UNPLACED  999
#define CSV_BUF_BYTES 32768
#define REC_BUF_BYTES 262144   /* verbose boards + top-N at end */
#define SPLIT_DEPTH 4           /* max prefix decisions before search-parallel workers start */
/* Frontier tasks per worker in search-parallel mode.  No CLI knob: on a 4-core
 * machine 16..512 ran alike (the search is bound by memory bandwidth, not by
 * scheduling) and far larger values slowed the serial frontier build.
 * Re-measure against independent single-thread processes before changing it. */
#define SPLIT_TASKS_PER_THREAD 16
/* Max length of a config id, read side included.  Every written board is named
 * "<input id>_<sol_id>", so ids grow by a few characters per pass when output is
 * fed back in; 256 leaves room for a long id and dozens of passes. */
#define CONFIG_ID_LEN 256

/* -- Inline RNG (xoroshiro128++ + splitmix64) ---------------------------------- *
 * Mirrors the Stage B generator in E555_database.h so the two halves of the
 * pipeline randomize identically.  The backtracker is standalone and does not
 * include that header, so the three primitives are repeated here.
 *
 * Streams are derived, never shared: each greedy dive builds its own RNG from
 * (master seed, record index, restart index) via splitmix64, so parallel dives
 * need no locking and no per-thread generator state. */

typedef struct { uint64_t s[2]; } RNG;

static inline uint64_t rotl64(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

static inline uint64_t splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static inline uint64_t rng_next(RNG *r) {
    uint64_t s0 = r->s[0], s1 = r->s[1];
    uint64_t result = rotl64(s0 + s1, 17) + s0;
    s1 ^= s0;
    r->s[0] = rotl64(s0, 49) ^ s1 ^ (s1 << 21);
    r->s[1] = rotl64(s1, 28);
    return result;
}

/* Unbiased uniform draw in [0, n) (Lemire's method). */
static inline uint32_t rng_uniform(RNG *r, uint32_t n) {
    if (n <= 1) return 0;
    uint64_t m = (uint64_t)(uint32_t)rng_next(r) * (uint64_t)n;
    uint32_t leftover = (uint32_t)m;
    if (leftover < n) {
        uint32_t threshold = (uint32_t)(0u - n) % n;
        while (leftover < threshold) {
            m = (uint64_t)(uint32_t)rng_next(r) * (uint64_t)n;
            leftover = (uint32_t)m;
        }
    }
    return (uint32_t)(m >> 32);
}

static inline RNG rng_for(uint64_t master, uint64_t a, uint64_t b) {
    uint64_t h = splitmix64(master
        ^ (a * 0x9E3779B97F4A7C15ULL)
        ^ (b * 0xBF58476D1CE4E5B9ULL));
    RNG r; r.s[0] = h; r.s[1] = splitmix64(h);
    return r;
}

/* -- Seed data ---------------------------------------------------------------- */

static int g_seed_top[NUM_PIECES];
static int g_seed_right[NUM_PIECES];
static int g_seed_bottom[NUM_PIECES];
static int g_seed_left[NUM_PIECES];
static int g_piece_zero_count[NUM_PIECES]; /* 0=inner, 1=edge, 2=corner */
static uint8_t g_piece_spin_mask[NUM_PIECES]; /* one bit per distinct orientation */

/* Pre-classified by frame-degree: g_pieces_by_zero[d][i] = pid for degree d */
static int g_pieces_by_zero[3][NUM_PIECES];
static int g_pieces_by_zero_n[3];
static int8_t g_edge_inner[NUM_PIECES];  /* an edge piece's face opposite its grey one; -1 otherwise */

/* -- Holes -------------------------------------------------------------------- */

static int  g_holes[NUM_PIECES];
static bool g_holes_active = false;

/* -- Clue pieces -------------------------------------------------------------- *
 * The table itself lives beside the board-geometry helpers below; these are the
 * two mask bits and the flag state, which print_cmd() needs before that point.
 * The bit values match CLUE_CENTER/CLUE_CORNERS in src/B_beam/E555_database.h. */

#define CLUE_CENTER   0x1u
#define CLUE_CORNERS  0x2u

static uint32_t g_clue_mask   = 0;   /* --clue_center | --clue_corners            */
static int      g_clue_orient = -1;  /* --clue_orient, in the CSV frame; -1 = auto */

/* -- Global configuration ----------------------------------------------------- */

static int         g_nthreads           = 0;
static long long   g_row_start          = 0;    /* --start_row: 0-based first record */
static long long   g_count              = 0;    /* --num_rows: 0 = every remaining record */
static bool        g_verbose            = false;
static int         g_best_output        = 0;    /* 0 = off: no global top-N partial tracks */

typedef enum { PAR_AUTO = 0, PAR_RECORDS, PAR_SEARCH } ParallelMode;
static ParallelMode g_parallel_mode     = PAR_AUTO;
static bool        g_search_parallel    = false; /* resolved after the CSV window is known */
static bool        g_dedup              = true;  /* default: exact post-holes duplicate skipping */
static bool        g_write_status       = false; /* --status: write output.csv.status.csv */

static const char *parallel_mode_name(ParallelMode m) {
    switch (m) {
        case PAR_AUTO:    return "auto";
        case PAR_RECORDS: return "records";
        case PAR_SEARCH:  return "search";
        default:          return "?";
    }
}
/* Jumping policy.  false (default): classic backtracker - a cell with no legal
 * candidate ends the branch (backtrack).  true (--jump): the impossible cell is
 * skipped and independent gaps elsewhere keep filling (best-partial mode).
 * 2sides/4sides use a dedicated exact side-growth DFS while still
 * requiring the user-facing --jump option to remain off. */
static bool        g_jump              = false;
static int         g_total_records      = 0;


/* How the log names an input row: "row N/T id", N counting the data rows of
 * the input file from 1 (comments and blank lines not counted), T of them. */
static const char *row_tag(char *buf, size_t sz, long long row, const char *id) {
    snprintf(buf, sz, "row %lld/%d %s", row, g_total_records, id);
    return buf;
}
static double      g_t_start_wall       = 0.0;
static int         g_rotation           = 0;    /* --rotate K */
static uint64_t    g_solution_limit     = 1;    /* per record; 0 = enumerate all */

/* --early_release N: the DFS leaf sits N cells before the end of the search
 * sequence, so the search stops at a break-free board that still has N of its
 * searched cells empty.  0 = off, the leaf is the end of the sequence.  Only the
 * leaf moves: the released cells stay in every completion prune, so the search
 * above the gate is exactly the full one.  For a static order the released cells
 * are the last N of the sequence order_key() builds, which is how --reverse
 * moves the gate; under mrv they are whichever N cells are still empty. */
static int         g_early_release      = 0;
/* --early_release R,C: the gate falls right after the search places cell (R,C),
 * CSV frame, row first.  Each record's K is then the number of its searched
 * cells that come after that cell in --order (static orders only).  -1 = off. */
static int         g_release_row        = -1;
static int         g_release_col        = -1;
static inline bool release_on(void) { return g_early_release > 0 || g_release_row >= 0; }
/* The --early_release setting as one int (the resume identifier compares it):
 * K, or RELEASE_CELL_CODE + R*16 + C for a cell; release_text() prints it. */
#define RELEASE_CELL_CODE 1000
static inline int release_code(void) {
    return g_release_row >= 0 ? RELEASE_CELL_CODE + g_release_row * PUZZLE_SIDE + g_release_col
                              : g_early_release;
}
static void release_text(int code, char *buf, size_t n) {
    if (code >= RELEASE_CELL_CODE)
        snprintf(buf, n, "%d,%d", (code - RELEASE_CELL_CODE) / PUZZLE_SIDE,
                 (code - RELEASE_CELL_CODE) % PUZZLE_SIDE);
    else
        snprintf(buf, n, "%d", code);
}

/* --resume: rows carrying a resume identifier continue their search, every row
 * written carries one (format: "Resume identifier" below).  --resume_score S:
 * rows whose board scores below S are skipped and not written; -1 = off. */
static bool        g_resume             = false;
/* --no_colour_count: skip the colour/type accounting (remaining_feasibility_ex)
 * at the record root and after every placement.  The no-exact-fit cut stays.
 * For runs whose last cells are meant to take breaks; not recorded in the
 * resume identifier, like --hall, so it may change between runs. */
static bool        g_colour_count       = true;
/* --edge_supply: cut a path once the frame's inward edges need more breaks than
 * are left (edge_supply_deficit).  Like --hall, not recorded by --resume. */
static bool        g_edge_supply        = false;
/* --closing_cut: cut on the fewest breaks the open cells must still take (see
 * "Closing cut"); --break_mode any, lds and the exhaustive --holes auto. */
static bool        g_closing_cut        = false;
static int         g_resume_score       = -1;
/* Test hook, from the environment variable E555_BT_NODE_BUDGET: a record's
 * search stops as if its --time_limit had run out once it has visited this
 * many nodes (0 = off).  The node counter advances in NODE_TICK_BATCH steps on
 * one thread, so the stop lands on the same node every run -- which is what a
 * check needs to cut one search into sessions repeatably.  Not a user option. */
static unsigned long long g_test_node_budget = 0;

/* SIGINT/SIGTERM: the running searches stop as at their time limit and are
 * written (under --resume their identifier is the exact place to go on from);
 * rows not started yet are copied unchanged under --resume, else not written.
 * A second signal kills at once. */
static volatile sig_atomic_t g_stop = 0;
static void handle_stop(int sig) { g_stop = 1; signal(sig, SIG_DFL); }
static atomic_int g_stop_announced  = 0;
static atomic_int g_example_claimed = 0;  /* the row --verbose draws, see process_line */
static uint64_t   g_cnt_not_started = 0;
static void stop_announce(void) {
    if (atomic_exchange(&g_stop_announced, 1)) return;
    #pragma omp critical(stdout_print)
    { printf("\n[stop] signal: the running searches stop now and are written; rows not "
             "started are %s. A second signal kills.\n",
             g_resume ? "copied unchanged (--resume)" : "not written");
      fflush(stdout); }
}

/* Sequence position of the DFS leaf for a search over n_rem cells. */
static inline int search_gate(int n_rem, int k) {
    int g = n_rem - k;
    return g > 0 ? g : 0;
}

/* -- Mismatch budget ---------------------------------------------------------- */
/*
 * g_max_mismatch is the ABSOLUTE ceiling on broken internal edges in a completed
 * board (default 0 = exact).  A "broken edge" is an adjacency between two placed
 * pieces whose touching colors differ.  Border (gray-0) edges are structural and
 * always enforced exactly (never counted as a mismatch).
 *
 * The INPUT partial may itself carry broken edges (e.g. when re-reading this
 * program's own output).  Those input breaks count against the ceiling: an input
 * that already has more than g_max_mismatch breaks is dropped without searching.
 * Iterative deepening runs k = input_breaks .. g_max_mismatch.  With an
 * exhaustive break policy and no cutoff, the first completed level has the
 * minimum number of breaks.  Exhaustive ranking within that level (including
 * the clustering tie-break) additionally requires --max_emitted 0.
 */
static int      g_max_mismatch     = 0;
/* Per-record wall-clock budget for the mismatch search (seconds).  -1 -> unset:
 * defaults to TIME_LIMIT_DEFAULT when --breaks>0, else unlimited.  An
 * explicit 0 means unlimited.  When the budget elapses the search stops and the
 * best board found so far (complete if any, else deepest partial) is reported.
 * Proving a board cannot be completed within K breaks can be exponential, so a
 * budget keeps the run bounded; K=0 (strict) ignores this and is unchanged. */
static double   g_time_limit_sec   = -1.0;
#define TIME_LIMIT_DEFAULT 30.0

/* Break placement policy: two heuristics and two proof engines.
 *
 *   stuck (default): greedy dives, no backtracking (greedy_dive()).  An exact
 *     fit where one exists, else a minimal break; every dive completes, and
 *     --restarts keeps the best of many.  Fast triage; proves nothing.
 *   ratchet: exact search between breaks, each break committed where that
 *     search got stuck and never revisited (run_ratchet()).  Proves nothing.
 *     The default, and only, break mode of 2sides/4sides.
 *   any: breaks tried at every cell besides the exact fits; complete within
 *     the budget but exponentially wide, so pair it with --time_limit.
 *   lds: a cell with no exact fit tries every break class; a break where an
 *     exact fit exists costs one discrepancy, at most D per path, with D
 *     widening 0,1,2,... inside each level (capped by --lds_max).
 *
 *   schedule: a depth-first search whose breaks unlock one by one as the tail
 *     fills, all of them in its first SC_SPREAD (run_schedule()).  Every
 *     completion lowers the ceiling to its breaks minus one.  Proves nothing.
 *
 * any and lds deepen k = input_breaks .. budget, so an exhausted level proves
 * that no completion has <= k broken edges.  With --breaks 0 the mode does not
 * matter: collect_candidates() gathers no break placements. */
typedef enum { BREAK_STUCK = 0, BREAK_ANY, BREAK_LDS, BREAK_RATCHET,
               BREAK_SCHEDULE } BreakMode;
static BreakMode g_break_mode = BREAK_STUCK;
static bool      g_break_mode_given = false;  /* 2sides/4sides default to ratchet */
static int       g_lds_max    = -1;   /* -1 = no cap beyond the break budget */
/* ratchet: node cap per exact search between breaks (0 = until exhausted).  A
 * node count, not a time, so the committed boards do not depend on the thread
 * count or the load.  The side sweeps run no cuts, so their first search
 * rarely exhausts, even on a tail: cap them (1M).  On wide open regions any
 * order needs a cap (10M did best on open interiors); on tails the other
 * orders exhaust quickly. */
#define RATCHET_NODES_DEFAULT 0ULL
static unsigned long long g_ratchet_nodes = RATCHET_NODES_DEFAULT;
/* ratchet: greedy dives scoring each candidate's continuation; the fewest
 * breaks to complete wins (ratchet_rollout(); 0 = the deepest continuation).
 * Rollouts cut about ten breaks off the depth rule; 100 gained about one more
 * than 30 for three times the time; the default is 32. */
#define RATCHET_ROLLOUTS_DEFAULT 32
static int g_ratchet_rollouts = RATCHET_ROLLOUTS_DEFAULT;

/* schedule (run_schedule()): the record's tail of m open cells and its break
 * ceiling K (--breaks minus the input's breaks).  Break j = 1..K unlocks once
 * floor(SC_SPREAD * m * (j-1) / K) tail cells are placed: the first at once,
 * the last SC_SPREAD of the way in.  Blackwood's ten unlock points over his
 * last 56 cells sit close to SC_SPREAD = 0.7.  Each record runs SC_RESTARTS
 * searches (--restarts overrides), each capped at SC_NODES nodes; restart r > 0
 * shuffles every break class of the candidate lists.  The spread can be tried
 * without a rebuild through E555_SCHED_SPREAD (a tuning knob, not an option). */
#ifndef SC_SPREAD
#define SC_SPREAD   0.70
#endif
#ifndef SC_RESTARTS
#define SC_RESTARTS 16
#endif
#ifndef SC_NODES
#define SC_NODES    20000000ULL
#endif
static int                g_sched_spread_milli = (int)(SC_SPREAD * 1000.0 + 0.5);
static int                g_sched_restarts     = SC_RESTARTS;
static unsigned long long g_sched_nodes        = SC_NODES;
static bool               g_restarts_given     = false;
static bool               g_order_given        = false;
static bool               g_sched_isolated     = false; /* E555_SCHED_ISOLATED=1: on */

/* --holes auto: repair complete boards hole by hole (run_holes_auto()).
 * --hole_cells, the largest hole with its donors, is the one knob; the rest
 * are constants (-D at build time to experiment): donors per hole, units
 * merged per subset, the node cap of an exhaustive hole search (which keeps
 * the output repeatable), the most breaks a hole may touch and still get the
 * exhaustive search instead of the ratchet, and the batch size. */
#define HOLE_CELLS_DEFAULT 40
static bool g_holes_auto   = false;
static int  g_hole_cells   = HOLE_CELLS_DEFAULT;
static bool g_breaks_given = false;   /* --breaks is refused with --holes auto */
#ifndef HOLE_DONORS
#define HOLE_DONORS 8
#endif
#ifndef HOLE_UNITS
#define HOLE_UNITS 3
#endif
#ifndef HOLE_NODES
#define HOLE_NODES 10000000ULL
#endif
#ifndef HOLE_EXACT_BREAKS
#define HOLE_EXACT_BREAKS 3
#endif
#define HOLE_BATCH 16
#define MAX_HOLES  1024

/* Greedy-dive controls (stuck mode; lcv also in the ratchet's rollouts).  A few
 * thousand dives a second per core; raise --restarts freely, the cost is
 * linear and the boards keep coming out distinct. */
static long long g_stuck_restarts = 50000;  /* independent randomized dives per record */
static bool      g_lcv            = true;   /* value ordering in the dive; --no_lcv */
static uint64_t  g_rng_master     = 0;      /* seeded from the clock + pid in main() */

static const char *break_mode_name(BreakMode m) {
    switch (m) {
        case BREAK_STUCK: return "stuck";
        case BREAK_ANY:   return "any";
        case BREAK_LDS:   return "lds";
        case BREAK_RATCHET: return "ratchet";
        case BREAK_SCHEDULE: return "schedule";
        default:          return "?";
    }
}

/* Hall is exact but costly.  The default runs it once, at the record root,
 * where it can prove a record infeasible or raise the first budget level.
 * Below the root it is opt-in (adaptive: periodically and near the leaves): on
 * real tails it cut almost nothing there for a large share of the time, and
 * what it cuts are partials a later break-tolerant stage could still use. */
typedef enum { HALL_OFF = 0, HALL_ROOT, HALL_ADAPTIVE, HALL_ALWAYS } HallMode;
static HallMode g_hall_mode = HALL_ROOT;
static int      g_hall_stride = 8;       /* adaptive: every N placed tail cells */
static int      g_hall_small  = 32;      /* adaptive: always when <= this many cells remain */
#define HALL_TIGHT_DOMAIN 4
#define HALL_TIGHT_CELLS  4

static const char *hall_mode_name(HallMode m) {
    switch (m) {
        case HALL_OFF:      return "off";
        case HALL_ROOT:     return "root";
        case HALL_ADAPTIVE: return "adaptive";
        case HALL_ALWAYS:   return "always";
        default:            return "?";
    }
}

/* -- Traversal order --------------------------------------------------------- */
typedef enum {
    ORD_ROWMAJOR = 0,  /* (r asc, c asc) */
    ORD_COLMAJOR,      /* (c asc, r asc) */
    ORD_SNAKE,         /* boustrophedon by row */
    ORD_SPIRAL,        /* outside-in (border rings first) */
    ORD_CENTEROUT,     /* inside-out (center first) */
    ORD_SPIRALOUT,     /* inside-out ring path ending at the top-left corner */
    ORD_FRONTIER,      /* dynamic, layered: the most-constrained cell of the innermost
                        * unfinished layer around the placed pieces (see frontier_layers) */
    ORD_MRV,           /* dynamic: most-constrained cell; row-major tie break,
                        * or column-major when --reverse is given */
    ORD_2SIDES,        /* exact side-growth: left/right layers, one cell per row */
    ORD_4SIDES         /* exact side-growth: left/right/bottom/top layers */
} OrderMode;
static OrderMode g_order_mode = ORD_MRV;
static bool g_reverse = false;   /* --reverse: reversed traversal; mrv tie-break -> column-major */
/* --frame_last: no frame cell (row or column 0 or 15) is searched while an inner
 * cell is still open.  Static orders sort the frame cells after the inner ones,
 * frontier puts them in layers after the last inner layer, mrv skips them,
 * 2sides/4sides sweep their inner layers and then the frame cells in sweep
 * order; the order within each part is unchanged.  The frame cells stay in
 * every prune, so a frame cell left without a fitting edge still ends the path
 * (side growth runs no prunes: it defers the cell). */
static bool g_frame_last = false;
static inline bool is_frame_cell(int r, int c) {
    return r == 0 || c == 0 || r == PUZZLE_SIDE - 1 || c == PUZZLE_SIDE - 1;
}

/* -- Stop band (--stop_row / --stop_column) ----------------------------------- *
 * Search only rows (columns) 0..N and emit every distinct filling: the shape the
 * finalizer resumes from with --finalize_from N (N counts as in the beamer).
 * --reverse anchors the band at the far side (15-N..15) and also flips the
 * static traversal.  Membership is decided in the CSV frame, so under --rotate
 * a search-frame cell is mapped back first (cell_in_band_search). */
static int  g_stop_n      = -1;      /* band size - 1; -1 = no stop option */
static bool g_stop_isrow  = true;    /* true: --stop_row, false: --stop_column */
static bool g_stop_active = false;
static bool g_with_frame  = false;   /* --with_frame: the 60 frame cells join the band */
static bool g_with_clue_regions = false;   /* --with_clue_regions: the five 2x2 clue blocks join it */

/* --with_clue_regions adds the five 2x2 clue blocks to the band: the centre
 * (rows 7-8 x cols 7-8) and the inner corners (rows 1-2 / 13-14 x cols 1-2 /
 * 13-14).  Held block cells survive the cut, missing ones are searched, and the
 * band counts once they close, ready for E555_finalizer --freeze_clues.  The
 * set maps onto itself under a quarter turn. */
static inline bool cell_in_clue_region(int r, int c) {
    const bool rr = (r >= 1 && r <= 2) || (r >= 13 && r <= 14);
    const bool cc = (c >= 1 && c <= 2) || (c >= 13 && c <= 14);
    return (rr && cc) || ((r == 7 || r == 8) && (c == 7 || c == 8));
}

/* The band predicate.  --with_frame adds the 60 frame cells, which keeps a
 * fixed border through a whirlpool lap: held frame cells survive the cut,
 * missing ones are searched, and a band counts only once its frame closes. */
static inline bool cell_in_band(int r, int c) {
    if (!g_stop_active) return true;
    if (g_with_frame && (r == 0 || r == PUZZLE_SIDE - 1 ||
                         c == 0 || c == PUZZLE_SIDE - 1)) return true;
    if (g_with_clue_regions && cell_in_clue_region(r, c)) return true;
    int v = g_stop_isrow ? r : c;
    return g_reverse ? (v >= PUZZLE_SIDE - 1 - g_stop_n) : (v <= g_stop_n);
}

/* Band membership for a cell of the search board (rotated frame under
 * --rotate K): apply apply_rotation_k's per-turn step (4-K)&3 times to get back
 * to the CSV frame. */
static inline bool cell_in_band_search(int r, int c) {
    if (!g_stop_active) return true;
    if (g_rotation > 0) {
        for (int q = (4 - g_rotation) & 3; q > 0; q--) {
            int tr = c, tc = PUZZLE_SIDE - 1 - r;
            r = tr; c = tc;
        }
    }
    return cell_in_band(r, c);
}

static const char *order_name(OrderMode m) {
    switch (m) {
        case ORD_ROWMAJOR:  return "rowmajor";
        case ORD_COLMAJOR:  return "colmajor";
        case ORD_SNAKE:     return "snake";
        case ORD_SPIRAL:    return "spiral";
        case ORD_CENTEROUT: return "centerout";
        case ORD_SPIRALOUT:  return "spiralout";
        case ORD_MRV:        return "mrv";
        case ORD_FRONTIER:   return "frontier";
        case ORD_2SIDES:     return "2sides";
        case ORD_4SIDES:    return "4sides";
        default:            return "?";
    }
}

/* The inverse of order_name(): the OrderMode a --order value names, or -1. */
static int order_from_name(const char *m) {
    for (int o = ORD_ROWMAJOR; o <= ORD_4SIDES; o++)
        if (strcmp(m, order_name((OrderMode)o)) == 0) return o;
    return -1;
}

/* -- --print_cmd ----------------------------------------------------------
 * The whole invocation with every flag carrying the value the run will really
 * use, from the command line or from a default. Copy the line and you have the
 * run. Prints and then continues, so a script can pass it on every run.
 * Every accepted flag must appear here; tests/check_script_flags.py enforces
 * it, because a hand-written printer drifts from its parser fast. */
static bool g_print_cmd = false;

static void print_cmd(const char *a0, const char *seed_path, const char *csv_path,
                      const char *out_path, const char *holes_path, int nt) {
    printf("[cmd] %s %s %s %s", a0, seed_path, csv_path, out_path);
    if (g_verbose)      printf(" --verbose");
    if (g_print_cmd)    printf(" --print_cmd");
    if (g_reverse)      printf(" --reverse");
    if (g_frame_last)   printf(" --frame_last");
    if (g_jump)         printf(" --jump");
    if (g_with_frame)   printf(" --with_frame");
    if (g_with_clue_regions) printf(" --with_clue_regions");
    if (g_write_status) printf(" --status");
    if (g_clue_mask & CLUE_CENTER)  printf(" --clue_center");
    if (g_clue_mask & CLUE_CORNERS) printf(" --clue_corners");
    if (g_clue_orient >= 0)         printf(" --clue_orient %d", g_clue_orient);
    printf(g_dedup ? " --dedup" : " --no_dedup");
    if (g_parallel_mode == PAR_SEARCH) printf(" --all_for_one");
    if (holes_path)     printf(" --holes %s", holes_path);
    if (g_holes_auto)   printf(" --hole_cells %d", g_hole_cells);
    printf(" --start_row %lld --num_rows %lld", g_row_start, g_count);
    if (g_best_output > 0) printf(" --best_n %d", g_best_output);
    if (g_stop_active)
        printf(" %s %d", g_stop_isrow ? "--stop_row" : "--stop_column", g_stop_n);
    printf(" --rotate %d", g_rotation);
    /* --holes auto: no --breaks (each board sets its own ceiling), and no
     * --break_mode unless given: the default picks an engine per hole. */
    printf(" --order %s", order_name(g_order_mode));
    if (!g_holes_auto || g_break_mode_given)
        printf(" --break_mode %s", break_mode_name(g_break_mode));
    if (!g_holes_auto) printf(" --breaks %d", g_max_mismatch);
    if (g_lds_max >= 0) printf(" --lds_max %d", g_lds_max);
    if (g_break_mode == BREAK_RATCHET || (g_holes_auto && !g_break_mode_given))
        printf(" --ratchet_nodes %llu --ratchet_rollouts %d", g_ratchet_nodes,
               g_ratchet_rollouts);
    printf(" --max_emitted %" PRIu64, g_solution_limit);
    if (g_release_row >= 0) printf(" --early_release %d,%d", g_release_row, g_release_col);
    else if (g_early_release > 0) printf(" --early_release %d", g_early_release);
    if (g_resume) printf(" --resume");
    if (g_resume_score >= 0) printf(" --resume_score %d", g_resume_score);
    printf(" --restarts %lld", g_break_mode == BREAK_SCHEDULE ? (long long)g_sched_restarts
                                                               : (long long)g_stuck_restarts);
    if (!g_lcv) printf(" --no_lcv");
    if (!g_colour_count) printf(" --no_colour_count");
    if (g_edge_supply)   printf(" --edge_supply");
    if (g_closing_cut)   printf(" --closing_cut");
    if (g_hall_mode == HALL_OFF) printf(" --no_hall");
    else                         printf(" --hall %s", hall_mode_name(g_hall_mode));
    printf(" --hall_stride %d --hall_min %d", g_hall_stride, g_hall_small);
    if (g_time_limit_sec >= 0) printf(" --time_limit %g", g_time_limit_sec);
    printf(" --threads %d\n", nt);
}

static inline bool order_is_side_growth(OrderMode m) {
    return m == ORD_2SIDES || m == ORD_4SIDES;
}

/* Side-growth modes are deliberately best-partial searches even though the
 * user-facing --jump switch remains off: they place exact pieces only, defer a
 * side cell that has no exact candidate, and do not let a completion-only
 * proof elsewhere on the board terminate lateral growth. */
static inline bool order_uses_soft_completion(OrderMode m) {
    return g_jump || order_is_side_growth(m);
}

static const char *effective_hall_name(void) {
    if (g_jump) return "off_jump";
    if (order_is_side_growth(g_order_mode)) return "off_side_growth";
    return hall_mode_name(g_hall_mode);
}

/* -- Global counters ---------------------------------------------------------- */

static uint64_t g_total_solutions    = 0;
static uint64_t g_records_processed  = 0;
static uint64_t g_cnt_invalid        = 0;
static uint64_t g_cnt_dropped        = 0;   /* input_breaks already exceed --breaks */
static uint64_t g_cnt_clue_conflict  = 0;   /* clue cell taken, or clue piece stranded */
static uint64_t g_cnt_duplicate      = 0;   /* post-holes board repeats an earlier row */
static uint64_t g_cnt_infeasible     = 0;
static uint64_t g_cnt_hall_infeasible= 0;
static uint64_t g_cnt_solution       = 0;
static uint64_t g_cnt_solution_cutoff= 0;
static uint64_t g_cnt_no_solution    = 0;
static uint64_t g_cnt_cutoff         = 0;
static uint64_t g_cnt_release_closed = 0;   /* --early_release R,C: cell not open */
/* --holes auto: rows improved, unchanged (no gain, or the time ran out first),
 * written as read (not complete, or no break), and the breaks removed. */
static uint64_t g_cnt_auto_improved  = 0;
static uint64_t g_cnt_auto_unchanged = 0;
static uint64_t g_cnt_auto_partial   = 0;
static uint64_t g_cnt_auto_perfect   = 0;
static uint64_t g_auto_removed       = 0;
static uint64_t g_feas_code_cnt[6]   = {0};

/* -- Best-partial-board tracking ---------------------------------------------- */

typedef struct {
    /* piece/board state at deepest point (rotated frame for display) */
    struct {
        struct {
            int16_t piece_id;
            uint8_t rotation;
            uint8_t top, right, bottom, left;
        } cell[PUZZLE_SIDE][PUZZLE_SIDE];
        uint64_t used[USED_WORDS];
    } board;
    /* initial board for this record (after holes, rotated frame) */
    struct {
        struct {
            int16_t piece_id;
            uint8_t rotation;
            uint8_t top, right, bottom, left;
        } cell[PUZZLE_SIDE][PUZZLE_SIDE];
        uint64_t used[USED_WORDS];
    } initial_board;
    int       n_total;           /* total pieces on best board */
    int       initial_n_placed;  /* pieces before DFS */
    int       n_added;           /* n_total - initial_n_placed */
    int       n_connected;       /* matched internal edges on this board */
    int       n_broken;          /* broken internal edges on this board */
    int       n_break_pieces;    /* distinct pieces incident to >=1 broken edge */
    int       deepest_row;       /* (row,col) of last DFS-placed piece */
    int       deepest_col;
    char      record_id[CONFIG_ID_LEN];
    long long row_num;
} BestPartial;

/*
 * Two separate top-N tracks: PURE (boards with 0 broken edges) and MISMATCH
 * (boards with >=1 broken edge).  Both rank by pieces first, then by connected
 * edges, then (mismatch) by fewer broken edges.  A pure input fills only the
 * pure track; a break-carrying input fills only the mismatch track.
 */
static BestPartial *g_best_pure       = NULL;
static int          g_best_pure_count = 0;
static BestPartial *g_best_mm         = NULL;
static int          g_best_mm_count   = 0;
/* Race-free fast-path floors for the global top-N tracks.  A value of 0 means
 * the track is not full yet; once full, it is the weakest retained n_total. */
static atomic_int   g_best_pure_floor;
static atomic_int   g_best_mm_floor;
static omp_lock_t   g_best_lock;

/* Per-record running best (pieces, then connected edges).  best_board holds the
 * full board for that best, so it can be streamed to output.csv at end-of-record.
 * Protected by g_best_lock when updated from parallel workers. */
struct Board; /* forward: defined below */
typedef struct {
    atomic_int best_total; /* max pieces reached on this record; worker-read */
    int best_connected;  /* matched internal edges at that board */
    int best_broken;     /* broken internal edges at that board */
    int best_break_pieces;/* pieces touched by broken edges at that board */
    int deepest_row;     /* (row,col) of the last piece placed on that board */
    int deepest_col;
    struct Board *best_board; /* full board copy of the best (rotated frame) */
    /* E555 crash-recovery checkpoint state (protected by g_best_lock): next
     * wall-clock time a checkpoint line may be appended for this record, and
     * whether an improvement is still waiting to be flushed. */
    double ckpt_next;
    bool   ckpt_dirty;
} RecStat;
#define CKPT_MIN_INTERVAL_SEC 10.0

/* -- Output files ------------------------------------------------------------- */

static FILE *g_stream_csv = NULL;   /* mandatory output.csv: best line per record */
static FILE *g_status_csv = NULL;   /* optional --status per-record diagnostics */
static FILE *g_ckpt_csv   = NULL;   /* append-only crash-recovery checkpoint;
                                     * last line per record = its best so far.
                                     * Removed on clean completion. */
static FILE *g_band_csv   = NULL;   /* --stop_row/--stop_column: one line per band
                                     * filling.  Unlike output.csv, which holds a
                                     * single best board per record, this streams
                                     * every emission as the search finds it. */
static uint64_t g_band_emitted  = 0; /* bands written */
static uint64_t g_band_rejected = 0; /* bands dropped for carrying a broken edge */


/* -- Utilities ---------------------------------------------------------------- */

/* Report and stop at once: _exit, not exit, so a fatal error reached while
   other threads are alive cannot hang in the library teardown (the OpenMP
   runtime's included). Only the log streams are flushed. */
static void fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "Fatal: "); vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n"); va_end(ap);
    fflush(stdout); fflush(stderr);
    _exit(EXIT_FAILURE);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p && n) fatal("malloc(%zu) failed", n);
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q && n) fatal("realloc(%zu) failed", n);
    return q;
}

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p) fatal("strdup failed");
    return p;
}

static double elapsed_wall(void) { return omp_get_wtime() - g_t_start_wall; }

static void appendf(char *buf, size_t cap, size_t *off, const char *fmt, ...) {
    if (*off >= cap) fatal("output buffer overflow (increase REC_BUF_BYTES)");
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *off)
        fatal("output buffer too small (increase REC_BUF_BYTES)");
    *off += (size_t)n;
}

static void checked_fwrite(const void *ptr, size_t sz, size_t cnt, FILE *f, const char *path) {
    if (!sz || !cnt) return;
    if (fwrite(ptr, sz, cnt, f) != cnt)
        fatal("write failed for %s: %s", path, strerror(errno ? errno : EIO));
}

static void checked_fflush(FILE *f, const char *path) {
    if (fflush(f) != 0) fatal("fflush failed for %s: %s", path, strerror(errno));
}

static void checked_fclose(FILE *f, const char *path) {
    if (!f) return;
    if (fflush(f) != 0) { int e = errno; fclose(f); fatal("fflush failed for %s: %s", path, strerror(e)); }
    if (fclose(f) != 0) fatal("fclose failed for %s: %s", path, strerror(errno));
}

/* -- Piece / board structures ------------------------------------------------- */

typedef struct {
    int16_t piece_id;
    uint8_t rotation;
    uint8_t top, right, bottom, left;
} Oriented;

/* Every piece in every orientation, built once (1024 entries). */
static Oriented g_oriented[NUM_PIECES][4];
/* Colours on any side of each piece: a frontier cell (FcState) whose placed neighbours
 * demand a colour the piece lacks cannot hold it in any orientation. */
static uint32_t g_piece_cols[NUM_PIECES];
_Static_assert(NUM_COLORS <= 32, "need_cols stores one bit per colour");

typedef struct Board {
    Oriented cell[PUZZLE_SIDE][PUZZLE_SIDE];
    uint64_t used[USED_WORDS];
    /* Incremental piece-availability, maintained by board_place/board_unplace so
     * the remaining-subproblem feasibility prune is O(NUM_COLORS) instead of a
     * full 256-piece rescan.  avail_color[k] = occurrences of color k across the
     * four sides of all still-UNUSED pieces; avail_type[z] = count of unused
     * pieces with frame-degree z (0=inner,1=edge,2=corner).  These trail `used`
     * so copying only the cell+used prefix (BestPartial) stays correct. */
    int16_t  avail_color[NUM_COLORS];
    int16_t  avail_type[3];
} Board;

typedef struct { int8_t row, col; } Cell;
typedef struct {
    uint16_t pid;
    uint8_t  spin;
    uint8_t  breaks;
} Candidate;

/* Shared live state for one record search: the cancellation flag (C11 atomics
 * so time-limit cancellation is race-free when search-parallel workers are
 * active), an approximate node counter (each thread adds its batch when its
 * local counter wraps), and the next-heartbeat timestamp for the periodic
 * progress line (CAS-claimed so exactly one thread prints per interval). */
enum { STOP_NONE = 0, STOP_SOLUTION_LIMIT = 1, STOP_TIMEOUT = 2,
       STOP_RESUME_MISMATCH = 4 /* a resume path left the candidate lists */ };
typedef struct {
    atomic_int    requested;   /* bitmask of STOP_* reasons */
    atomic_llong  hb_next_ms;  /* next heartbeat, ms since g_t_start_wall */
    atomic_ullong nodes;       /* approximate nodes visited on this record */
    atomic_ullong solutions;   /* complete leaves found on this record */
} SearchLive;
#define HEARTBEAT_SEC 30.0
static inline void search_stop_init(SearchLive *s) {
    atomic_store_explicit(&s->requested, STOP_NONE, memory_order_relaxed);
}
static inline void search_live_init(SearchLive *s) {
    search_stop_init(s);
    atomic_store_explicit(&s->nodes, 0, memory_order_relaxed);
    atomic_store_explicit(&s->solutions, 0, memory_order_relaxed);
    long long first = (long long)((elapsed_wall() + HEARTBEAT_SEC) * 1000.0);
    atomic_store_explicit(&s->hb_next_ms, first, memory_order_relaxed);
}
static inline int search_stop_reason(const SearchLive *s) {
    return atomic_load_explicit(&s->requested, memory_order_relaxed);
}
static inline bool search_stop_requested(const SearchLive *s) {
    return search_stop_reason(s) != STOP_NONE;
}
static inline void search_request_stop(SearchLive *s, int reason) {
    atomic_fetch_or_explicit(&s->requested, reason, memory_order_relaxed);
}
static inline bool claim_complete_solution(SearchLive *s) {
    if (g_solution_limit == 0) {
        atomic_fetch_add_explicit(&s->solutions, 1, memory_order_relaxed);
        return true;
    }
    unsigned long long old =
        atomic_load_explicit(&s->solutions, memory_order_relaxed);
    for (;;) {
        if (old >= g_solution_limit) {
            search_request_stop(s, STOP_SOLUTION_LIMIT);
            return false;
        }
        if (atomic_compare_exchange_weak_explicit(&s->solutions, &old, old + 1ULL,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
            if (old + 1ULL >= g_solution_limit)
                search_request_stop(s, STOP_SOLUTION_LIMIT);
            return true;
        }
    }
}

/* --resume: where one record's serial DFS starts and where it stopped.  The
 * input path is the identifier's at=PATH, turned into search-frame keys
 * (pid*4+spin); while `following`, the DFS re-places it and skips the siblings
 * before it.  The output path is captured once, at the first stop, in CSV keys
 * (P*4+S with S the CSV rotation), ready to be written as the next at=.  See
 * "Resume identifier" for the format. */
typedef struct ResumeCursor {
    int      n_in;                  /* input path length (0 = the root) */
    uint16_t in[MAX_SEQ_LEN];       /* search-frame keys */
    bool     in_after;              /* at=PATH+: PATH's last subtree is done */
    bool     following;             /* still re-placing the input path */
    bool     mismatch;              /* the input path left the candidate lists */
    int      mismatch_depth;
    bool     captured;              /* the output path below is set */
    int      n_out;
    uint16_t out[MAX_SEQ_LEN];      /* CSV keys */
    bool     out_after;
    /* --break_mode schedule: the restart the output path belongs to, its
     * ceiling and the nodes it had spent (identifier keys restart, cap, nodes). */
    int      s_restart, s_cap;
    unsigned long long s_nodes;
} ResumeCursor;

/* --break_mode schedule: one search's own state (each search is serial).
 * unlock[t]: the breaks allowed once t tail cells are placed, input breaks
 * included; cap: the ceiling, lowered to a completion's breaks minus one;
 * cell_brk: the broken edges each cell carries (breaks stay isolated);
 * path_hash[pos]: keys the candidate shuffle at that depth from the path, so a
 * resumed search shuffles exactly as the search it continues; seed 0: restart
 * 0, no shuffle. */
typedef struct {
    int16_t  unlock[MAX_SEQ_LEN + 1];
    int      cap;
    uint8_t  cell_brk[PUZZLE_SIDE][PUZZLE_SIDE];
    uint64_t seed;
    uint64_t path_hash[MAX_SEQ_LEN + 1];
    uint64_t completions;
} SchedState;

/* Read-only per-search context, one per (record, budget level, lds allowance,
 * or ratchet search).  rstat and live point at shared per-record state (lock-
 * and atomic-protected); the rest is immutable during the search, so workers
 * share it. */
typedef struct {
    const char  *config_id;
    long long    row;            /* 1-based input data row */
    const char  *tag;            /* "row N/T id": the log's name for the row */
    int          initial_n_placed;
    int          initial_connected;
    const Board *initial_board;
    RecStat     *rstat;
    SearchLive  *live;
    OrderMode    mode;
    int          k_budget;       /* absolute break ceiling at this level */
    int          input_breaks;   /* breaks already in the input partial */
    int          lds_D;          /* voluntary-break allowance (BREAK_LDS) */
    double       record_start;   /* absolute omp_get_wtime at record entry */
    double       deadline;       /* wall-clock deadline; 0 = none */
    bool         collect;        /* gather complete boards in MismatchResult */
    int          release;        /* --early_release K of this record (0 = off) */
    const int8_t (*layer)[PUZZLE_SIDE]; /* --order frontier: this record's layers */
    ResumeCursor *resume;        /* --resume: this record's cursor; else NULL.
                                  * Mutated by the (serial) DFS that owns it. */
    /* ratchet: one serial exact search between breaks (else all NULL/0).
     * node_count counts its nodes exactly and stops it at node_cap; rec_live
     * and rec_rstat are the record's, for the heartbeat; step counts the
     * stuck cells broken through so far. */
    unsigned long long *node_count;
    unsigned long long  node_cap;
    SearchLive  *rec_live;
    RecStat     *rec_rstat;
    int          step;
    /* exact_only: candidates are exact fits only, though the cell choice and
     * the cuts see the whole budget (the ratchet's searches).  hole: the
     * --holes auto hole being searched, 1-based, for the heartbeat; 0 = none. */
    bool         exact_only;
    int          hole;
    bool         closing;        /* --closing_cut applies to this search */
    /* --break_mode schedule: this search's state (run_schedule()); NULL in
     * every other mode, whose searches are then exactly as before. */
    SchedState  *sched;
} SearchCtx;
static inline uint64_t piece_bit(int pid) { return 1ULL << (pid & 63); }
static inline bool used_test(const uint64_t u[], int pid) { return (u[pid>>6] & piece_bit(pid)) != 0; }
static inline void used_set  (uint64_t u[], int pid) { u[pid>>6] |=  piece_bit(pid); }
static inline void used_clear(uint64_t u[], int pid) { u[pid>>6] &= ~piece_bit(pid); }

/* CCW quarter-turn rotation: top=e[s], right=e[s+1], bottom=e[s+2], left=e[s+3] */
static Oriented make_oriented_uncached(int piece_id, int spin) {
    const int e[4] = { g_seed_top[piece_id], g_seed_right[piece_id],
                       g_seed_bottom[piece_id], g_seed_left[piece_id] };
    Oriented o;
    o.piece_id = (int16_t)piece_id;
    o.rotation = (uint8_t)spin;
    o.top    = (uint8_t)e[(0 + spin) & 3];
    o.right  = (uint8_t)e[(1 + spin) & 3];
    o.bottom = (uint8_t)e[(2 + spin) & 3];
    o.left   = (uint8_t)e[(3 + spin) & 3];
    return o;
}

static void build_oriented_cache(void) {
    int distinct_total = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        uint8_t mask = 0;
        for (int spin = 0; spin < 4; spin++) {
            g_oriented[pid][spin] = make_oriented_uncached(pid, spin);
            bool duplicate = false;
            for (int prev = 0; prev < spin; prev++) {
                const Oriented *a = &g_oriented[pid][spin];
                const Oriented *b = &g_oriented[pid][prev];
                if (a->top == b->top && a->right == b->right &&
                    a->bottom == b->bottom && a->left == b->left) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                mask |= (uint8_t)(1u << spin);
                distinct_total++;
            }
        }
        g_piece_spin_mask[pid] = mask;
        const Oriented *o = &g_oriented[pid][0];
        g_piece_cols[pid] = (1u << o->top) | (1u << o->right) |
                            (1u << o->bottom) | (1u << o->left);
    }
    printf("[seed] distinct oriented pieces=%d/%d (rotational duplicates removed)\n",
           distinct_total, NUM_PIECES * 4);
}

static inline Oriented make_oriented(int piece_id, int spin) {
    return g_oriented[piece_id][spin & 3];
}

static void board_init(Board *b) {
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            b->cell[r][c].piece_id = EMPTY_PIECE;
    memset(b->used, 0, sizeof(b->used));
    /* All pieces start unused: seed the availability counters with the full
     * totals (cheap, runs once per board construction, never in the DFS). */
    memset(b->avail_color, 0, sizeof(b->avail_color));
    b->avail_type[0] = b->avail_type[1] = b->avail_type[2] = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        b->avail_color[g_seed_top[pid]]++;
        b->avail_color[g_seed_right[pid]]++;
        b->avail_color[g_seed_bottom[pid]]++;
        b->avail_color[g_seed_left[pid]]++;
        int z = g_piece_zero_count[pid];
        if (z >= 0 && z <= 2) b->avail_type[z]++;
    }
}

static inline void board_place(Board *b, int r, int c, int pid, int spin) {
    b->cell[r][c] = g_oriented[pid][spin & 3];
    used_set(b->used, pid);
    b->avail_color[g_seed_top[pid]]--;
    b->avail_color[g_seed_right[pid]]--;
    b->avail_color[g_seed_bottom[pid]]--;
    b->avail_color[g_seed_left[pid]]--;
    int z = g_piece_zero_count[pid];
    if (z >= 0 && z <= 2) b->avail_type[z]--;
}

static inline void board_unplace(Board *b, int r, int c) {
    int pid = (int)b->cell[r][c].piece_id;
    if (pid >= 0) {
        used_clear(b->used, pid);
        b->avail_color[g_seed_top[pid]]++;
        b->avail_color[g_seed_right[pid]]++;
        b->avail_color[g_seed_bottom[pid]]++;
        b->avail_color[g_seed_left[pid]]++;
        int z = g_piece_zero_count[pid];
        if (z >= 0 && z <= 2) b->avail_type[z]++;
    }
    b->cell[r][c].piece_id = EMPTY_PIECE;
}

/* O(1) count via popcnt */
static int board_count_placed(const Board *b) {
    int n = 0;
    for (int w = 0; w < USED_WORDS; w++)
        n += __builtin_popcountll(b->used[w]);
    return n;
}

/* Empty cells the search is actually allowed to fill.  Without a stop band that
 * is every empty cell, so this reduces to NUM_PIECES - board_count_placed(). */
static int board_count_searchable(const Board *b) {
    if (!g_stop_active) return NUM_PIECES - board_count_placed(b);
    int n = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            if (b->cell[r][c].piece_id == EMPTY_PIECE && cell_in_band_search(r, c))
                n++;
    return n;
}

/* Every band cell placed?  The DFS leaf tests this instead of "all 256 placed",
 * which a band search never reaches. */
static bool band_is_complete(const Board *b) {
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            if (cell_in_band_search(r, c) && b->cell[r][c].piece_id == EMPTY_PIECE)
                return false;
    return true;
}

static int cell_frame_degree(int row, int col) {
    return (row == 0) + (row == PUZZLE_SIDE-1) + (col == 0) + (col == PUZZLE_SIDE-1);
}

/* -- Board rotation ----------------------------------------------------------- */

/*
 * One CCW 90 deg rotation maps (r,c) -> (c, N-1-r) and increments piece spin by 1.
 * apply_rotation_k applies this k times.
 * Positions and spins of all placed pieces are remapped.
 */
static void apply_rotation_k(Board *dst, const Board *src, int k) {
    board_init(dst);
    if (k == 0) { *dst = *src; return; }
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &src->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) continue;
            int nr = r, nc = c;
            for (int q = 0; q < k; q++) {
                int tr = nc, tc = PUZZLE_SIDE - 1 - nr;
                nr = tr; nc = tc;
            }
            int new_spin = ((int)o->rotation + k) & 3;
            board_place(dst, nr, nc, (int)o->piece_id, new_spin);
        }
    }
}

/* Inverse rotation: (k CCW) -> (4-k CCW) */
static void inverse_rotation_k(Board *dst, const Board *src, int k) {
    apply_rotation_k(dst, src, (4 - k) & 3);
}

/* -- Seed loading ------------------------------------------------------------- */

/* -- Eternity II clue pieces -------------------------------------------------- *
 * The five published hint pieces, a verbatim copy of g_clue[4][CLUE_N] in
 * src/B_beam/E555_database.c (the source of truth; this tool links nothing).
 * Rows bottom-up, spins counter-clockwise, as in this file.  Entry 0 is the
 * centre clue, 1..4 the corner clues; --clue_corners means all four here, as in
 * the CP-SAT tools (the beamer can only hold the two it reaches).
 *
 * Orientation o: our row 0 is the puzzle side reached by turning the published
 * board o quarter-turns clockwise.  All four are legitimate, since a turned
 * solution still matches; a board commits to one once it carries a clue.
 */
#define CLUE_N        5
#define CLUE_ORIENTS  4

typedef struct { uint8_t row, col; uint16_t piece; uint8_t spin; } ClueCell;

static const ClueCell g_clue[CLUE_ORIENTS][CLUE_N] = {
    { { 7, 7,138,0}, { 2, 2,180,0}, { 2,13,248,3}, {13, 2,207,3}, {13,13,254,1} },  /*   0 deg */
    { { 8, 7,138,3}, { 2, 2,248,2}, { 2,13,254,0}, {13, 2,180,3}, {13,13,207,2} },  /*  90 deg */
    { { 8, 8,138,2}, { 2, 2,254,3}, { 2,13,207,1}, {13, 2,248,1}, {13,13,180,2} },  /* 180 deg */
    { { 7, 8,138,1}, { 2, 2,207,0}, { 2,13,180,1}, {13, 2,254,2}, {13,13,248,0} },  /* 270 deg */
};

/* Entry 0 follows --clue_center, the rest --clue_corners. */
static inline bool clue_entry_enabled(int k) {
    return (k == 0) ? (g_clue_mask & CLUE_CENTER) != 0
                    : (g_clue_mask & CLUE_CORNERS) != 0;
}

/*
 * --rotate turns the board before the search, so the clue set turns with it.
 * The table is closed under that turn, which is what lets --clue_orient name an
 * orientation in the CSV frame -- the frame the user reads a board in and the
 * frame the output is written back to -- and be carried into the search frame
 * by subtraction.
 */
static inline int clue_orient_in_search_frame(int csv_orient, int k) {
    return ((csv_orient - k) % CLUE_ORIENTS + CLUE_ORIENTS) % CLUE_ORIENTS;
}

/*
 * Prove that closure rather than trust the arithmetic: turning orientation o's
 * five entries k quarter-turns the way apply_rotation_k() turns a board must
 * land exactly on orientation clue_orient_in_search_frame(o, k)'s entries, same
 * pieces and same spins.  A sign error here would silently impose the wrong
 * clue set under --rotate, which no other check would notice.
 */
static void clue_selfcheck(void) {
    for (int o = 0; o < CLUE_ORIENTS; o++) {
        for (int e = 0; e < CLUE_N; e++)
            if (g_clue[o][e].piece >= NUM_PIECES)
                fatal("internal error: clue piece %u is out of range",
                      (unsigned)g_clue[o][e].piece);
        for (int k = 1; k < CLUE_ORIENTS; k++) {
            int target = clue_orient_in_search_frame(o, k);
            for (int e = 0; e < CLUE_N; e++) {
                int nr = g_clue[o][e].row, nc = g_clue[o][e].col;
                for (int q = 0; q < k; q++) {
                    int tr = nc, tc = PUZZLE_SIDE - 1 - nr;
                    nr = tr; nc = tc;
                }
                int ns = ((int)g_clue[o][e].spin + k) & 3;
                bool found = false;
                for (int f = 0; f < CLUE_N && !found; f++)
                    found = g_clue[target][f].row   == nr &&
                            g_clue[target][f].col   == nc &&
                            g_clue[target][f].piece == g_clue[o][e].piece &&
                            g_clue[target][f].spin  == ns;
                if (!found)
                    fatal("internal error: clue orientation %d turned %d quarter-turn(s) "
                          "does not land on orientation %d (piece %u -> r=%d c=%d spin=%d)",
                          o, k, target, (unsigned)g_clue[o][e].piece, nr, nc, ns);
            }
        }
    }
}

static void load_seed(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) fatal("cannot open seed '%s': %s", path, strerror(errno));

    int n_inner = 0, n_edge = 0, n_corner = 0, n_bad = 0;
    int color_count[NUM_COLORS] = {0};
    memset(g_pieces_by_zero_n, 0, sizeof(g_pieces_by_zero_n));

    for (int i = 0; i < NUM_PIECES; i++) {
        if (fscanf(f, "%d %d %d %d",
                   &g_seed_top[i], &g_seed_right[i],
                   &g_seed_bottom[i], &g_seed_left[i]) != 4)
            fatal("seed: need %d rows of 4 integers; failed at row %d", NUM_PIECES, i);
        int e[4] = { g_seed_top[i], g_seed_right[i], g_seed_bottom[i], g_seed_left[i] };
        for (int k = 0; k < 4; k++) {
            if (e[k] < 0 || e[k] > MAX_COLOR)
                fatal("seed row %d has color %d outside 0..%d", i, e[k], MAX_COLOR);
            color_count[e[k]]++;
        }
        int z = (g_seed_top[i]==0) + (g_seed_right[i]==0)
              + (g_seed_bottom[i]==0) + (g_seed_left[i]==0);
        g_piece_zero_count[i] = z;
        g_edge_inner[i] = -1;
        for (int k = 0; k < 4 && z == 1; k++)
            if (e[k] == 0) g_edge_inner[i] = (int8_t)e[(k + 2) & 3];
        if      (z == 0) { n_inner++; g_pieces_by_zero[0][g_pieces_by_zero_n[0]++] = i; }
        else if (z == 1) { n_edge++;  g_pieces_by_zero[1][g_pieces_by_zero_n[1]++] = i; }
        else if (z == 2) { n_corner++; g_pieces_by_zero[2][g_pieces_by_zero_n[2]++] = i; }
        else n_bad++;
    }
    int ch;
    do { ch = fgetc(f); } while (ch != EOF && (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'));
    if (ch != EOF)
        fatal("seed: extra data after row %d", NUM_PIECES - 1);
    fclose(f);

    printf("[seed] %d pieces: %d inner, %d edge, %d corner",
           NUM_PIECES, n_inner, n_edge, n_corner);
    if (n_bad) printf(", %d invalid", n_bad);
    printf("\n");
    if (n_inner != 196 || n_edge != 56 || n_corner != 4 || n_bad != 0)
        fatal("seed frame types are %d inner / %d edge / %d corner / %d invalid; "
              "expected 196/56/4/0", n_inner, n_edge, n_corner, n_bad);
    if (color_count[0] != 4 * PUZZLE_SIDE)
        fatal("seed color 0 occurs %d times, expected %d",
              color_count[0], 4 * PUZZLE_SIDE);
    fflush(stdout);
}

/* -- Holes loading (newline-aware) -------------------------------------------- */

/*
 * Reads NUM_PIECES integers from holes file.
 * Newlines, commas, and tabs all act as delimiters - the file can be written
 * as a 16x16 matrix with one row per line.
 * Comment lines (# prefix) are skipped.
 */
static bool load_holes(const char *path, int holes[NUM_PIECES], char *why, size_t why_sz) {
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(why, why_sz, "cannot open holes file '%s': %s", path, strerror(errno)); return false; }

    /* Read entire file into a buffer */
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f); snprintf(why, why_sz, "cannot seek holes file: %s", strerror(errno)); return false;
    }
    long fsz = ftell(f);
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f); snprintf(why, why_sz, "cannot rewind holes file: %s", strerror(errno)); return false;
    }
    if (fsz < 0) { fclose(f); snprintf(why, why_sz, "ftell failed for holes file"); return false; }
    char *raw = xmalloc((size_t)fsz + 1);
    size_t got = fread(raw, 1, (size_t)fsz, f);
    if (got != (size_t)fsz && ferror(f)) {
        int e = errno ? errno : EIO;
        free(raw); fclose(f);
        snprintf(why, why_sz, "cannot read holes file: %s", strerror(e));
        return false;
    }
    raw[got] = '\0';
    fclose(f);

    /* Strip comment lines (replace from # to \n with spaces) */
    for (char *p = raw; *p; p++) {
        if (*p == '#') {
            while (*p && *p != '\n') *p++ = ' ';
        }
    }

    int count = 0;
    char *p = raw;
    char *tok = strtok(p, ", \t\r\n");
    while (tok) {
        if (count >= NUM_PIECES) {
            free(raw);
            snprintf(why, why_sz, "holes: more than %d values", NUM_PIECES);
            return false;
        }
        char *end = NULL; errno = 0;
        long long v = strtoll(tok, &end, 10);
        if (errno || end == tok || *end) {
            free(raw);
            snprintf(why, why_sz, "holes: bad integer at value %d: '%s'", count, tok);
            return false;
        }
        if (v != 0 && v != 1) {
            free(raw);
            snprintf(why, why_sz, "holes: value %d is %lld; expected 0 or 1", count, v);
            return false;
        }
        holes[count++] = (int)v;
        tok = strtok(NULL, ", \t\r\n");
    }
    free(raw);

    if (count != NUM_PIECES) {
        snprintf(why, why_sz, "holes: got %d values, expected %d", count, NUM_PIECES);
        return false;
    }
    return true;
}

/* -- CSV parsing -------------------------------------------------------------- */

static bool parse_ll_token(const char *tok, long long *out) {
    if (!tok) return false;
    while (*tok == ' ' || *tok == '\t') tok++;
    if (!*tok) return false;
    char *end = NULL; errno = 0;
    long long v = strtoll(tok, &end, 10);
    if (errno || end == tok) return false;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end) return false;
    *out = v;
    return true;
}

/* Count comma-separated fields in a CSV line (trailing newline ignored). */
static int count_csv_fields(const char *line) {
    int n = 1;
    for (const char *p = line; *p && *p != '\n' && *p != '\r'; p++)
        if (*p == ',') n++;
    return n;
}

static bool parse_board_fields(char *const fields[], int n_fields, int first_pos,
                               int pos[NUM_PIECES], int rot[NUM_PIECES],
                               char *why, size_t why_sz) {
    if (first_pos < 0 || n_fields - first_pos != 2 * NUM_PIECES) {
        snprintf(why, why_sz, "layout has %d board fields, need exactly %d",
                 n_fields - first_pos, 2 * NUM_PIECES);
        return false;
    }
    long long v = 0;
    bool occupied[NUM_PIECES] = { false };
    for (int i = 0; i < NUM_PIECES; i++) {
        if (!parse_ll_token(fields[first_pos + i], &v)) {
            snprintf(why, why_sz, "bad pos[%d]", i);
            return false;
        }
        if (v != CSV_UNPLACED && (v < 0 || v >= NUM_PIECES)) {
            snprintf(why, why_sz, "pos[%d]=%lld out of range", i, v);
            return false;
        }
        if (v != CSV_UNPLACED) {
            if (occupied[v]) {
                snprintf(why, why_sz, "cell %lld occurs more than once in pos[]", v);
                return false;
            }
            occupied[v] = true;
        }
        pos[i] = (int)v;
    }
    for (int i = 0; i < NUM_PIECES; i++) {
        if (!parse_ll_token(fields[first_pos + NUM_PIECES + i], &v)) {
            snprintf(why, why_sz, "bad rot[%d]", i);
            return false;
        }
        if (v < 0 || v > 3) {
            snprintf(why, why_sz, "rot[%d]=%lld out of range", i, v);
            return false;
        }
        rot[i] = (int)v;
    }
    return true;
}

/*
 * Parse one of the documented, exact CSV layouts:
 *   canonical / Stage-B : config_id,meta,pos[256],rot[256]       (514 fields)
 *                         (meta is the score of a canonical row, or the
 *                          sol_id of a Stage-B beamer/finalizer row)
 *   legacy tailsolver   : config_id,sol_id,rank,pos[256],rot[256] (515 fields)
 *   --resume output     : config_id,score,identifier,pos[256],rot[256]
 *                         (515 fields; field 3 begins "bt", see "Resume
 *                          identifier"; *resume_out gets a copy of it)
 *
 * Only these layouts are accepted: a one-column shift would silently corrupt
 * every piece position.
 */
static bool parse_csv_line(const char *line,
                           char config_id_out[CONFIG_ID_LEN], long long *sol_id,
                           int pos[NUM_PIECES], int rot[NUM_PIECES],
                           char **resume_out, char *why, size_t why_sz) {
    *resume_out = NULL;
    const int beam_fields = 2 + 2 * NUM_PIECES;
    const int tail_fields = 3 + 2 * NUM_PIECES;
    int n_fields = count_csv_fields(line);
    if (n_fields != beam_fields && n_fields != tail_fields) {
        snprintf(why, why_sz, "got %d fields; expected %d (beam) or %d (tail)",
                 n_fields, beam_fields, tail_fields);
        return false;
    }

    char *buf = xstrdup(line);
    char *end = buf + strlen(buf);
    while (end > buf && (end[-1] == '\n' || end[-1] == '\r')) *--end = '\0';

    char **fields = xmalloc((size_t)n_fields * sizeof(*fields));
    char *pcur = buf;
    int got = 0;
    while (got < n_fields) {
        fields[got++] = strsep(&pcur, ",");
        if (!pcur) break;
    }
    if (got != n_fields) {
        snprintf(why, why_sz, "internal field-count mismatch (%d vs %d)", got, n_fields);
        free(fields); free(buf); return false;
    }

    char *tok = fields[0];
    while (*tok == ' ' || *tok == '\t') tok++;
    char *tok_end = tok + strlen(tok);
    while (tok_end > tok && (tok_end[-1] == ' ' || tok_end[-1] == '\t')) tok_end--;
    *tok_end = '\0';
    if (!*tok) {
        snprintf(why, why_sz, "empty config_id field");
        free(fields); free(buf); return false;
    }
    size_t cid_len = strlen(tok);
    if (cid_len >= CONFIG_ID_LEN) {
        snprintf(why, why_sz, "config_id length %zu exceeds limit %d",
                 cid_len, CONFIG_ID_LEN - 1);
        free(fields); free(buf); return false;
    }
    memcpy(config_id_out, tok, cid_len + 1);

    if (!parse_ll_token(fields[1], sol_id)) {
        snprintf(why, why_sz, "bad solution_id field");
        free(fields); free(buf); return false;
    }

    int first_pos = 2;
    if (n_fields == tail_fields) {
        char *f3 = fields[2];
        while (*f3 == ' ' || *f3 == '\t') f3++;
        long long rank = 0;
        if (strncmp(f3, "bt", 2) == 0) {
            char *e = f3 + strlen(f3);
            while (e > f3 && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
            *resume_out = xstrdup(f3);
        } else if (!parse_ll_token(f3, &rank)) {
            snprintf(why, why_sz, "bad rank/meta field");
            free(fields); free(buf); return false;
        }
        first_pos = 3;
    }

    bool ok = parse_board_fields(fields, n_fields, first_pos,
                                 pos, rot, why, why_sz);
    free(fields);
    free(buf);
    if (!ok) { free(*resume_out); *resume_out = NULL; }
    return ok;
}

/*
 * Reconstruct board from pos[]/rot[] arrays, then apply g_rotation CCW.
 * Holes are applied AFTER rotation (in the rotated frame) by the caller.
 */
static bool board_from_csv(Board *b,
                            const int pos[NUM_PIECES], const int rot[NUM_PIECES],
                            int *n_placed, char *why, size_t why_sz) {
    Board raw;
    board_init(&raw);
    *n_placed = 0;
    bool occupied[NUM_PIECES];
    memset(occupied, 0, sizeof(occupied));

    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (pos[pid] == CSV_UNPLACED) continue;
        if (pos[pid] < 0 || pos[pid] >= NUM_PIECES)
            { snprintf(why, why_sz, "piece %d: invalid pos %d", pid, pos[pid]); return false; }
        if (rot[pid] < 0 || rot[pid] > 3)
            { snprintf(why, why_sz, "piece %d: invalid rot %d", pid, rot[pid]); return false; }
        if (occupied[pos[pid]])
            { snprintf(why, why_sz, "cell %d occupied twice", pos[pid]); return false; }
        occupied[pos[pid]] = true;
        int r = pos[pid] / PUZZLE_SIDE;
        int c = pos[pid] % PUZZLE_SIDE;
        board_place(&raw, r, c, pid, rot[pid]);
        (*n_placed)++;
    }

    if (g_rotation > 0)
        apply_rotation_k(b, &raw, g_rotation);
    else
        *b = raw;

    return true;
}

/*
 * reconstruct the SEARCH-INITIAL board of a record: CSV pos/rot, then
 * rotation (inside board_from_csv), then holes (in the rotated frame).  Used
 * by process_line and by the duplicate-detection pass in main, so the state
 * that is hashed for deduplication is exactly the state that gets searched.
 */
/* Does (r,c) hold an enabled clue piece on its own cell, in its own spin, under
 * any orientation?  The table serves the search board as it is: under --rotate
 * the turned clue set is another orientation's entries (clue_selfcheck). */
static bool cell_holds_home_clue(const Board *b, int r, int c) {
    const Oriented *o = &b->cell[r][c];
    if (!g_clue_mask || o->piece_id == EMPTY_PIECE) return false;
    for (int q = 0; q < CLUE_ORIENTS; q++)
        for (int k = 0; k < CLUE_N; k++) {
            if (!clue_entry_enabled(k)) continue;
            const ClueCell *cc = &g_clue[q][k];
            if (cc->row == r && cc->col == c &&
                o->piece_id == (int16_t)cc->piece && o->rotation == cc->spin) return true;
        }
    return false;
}

static bool build_initial_board(const int pos[NUM_PIECES], const int rot[NUM_PIECES],
                                Board *b, int *n_placed, int *holes_applied,
                                char *why, size_t why_sz) {
    *holes_applied = 0;
    if (!board_from_csv(b, pos, rot, n_placed, why, why_sz))
        return false;
    if (g_holes_active) {
        for (int i = 0; i < NUM_PIECES; i++) {
            if (g_holes[i] == 0) continue;
            int r = i / PUZZLE_SIDE, c = i % PUZZLE_SIDE;
            if (b->cell[r][c].piece_id != EMPTY_PIECE) {
                board_unplace(b, r, c);
                (*n_placed)--;
                (*holes_applied)++;
            }
        }
    }
    /* With a stop band, everything outside it is cleared and its pieces go back
     * to the pool.  Without this a beamer partial that already carries rows
     * above the band would starve the band of pieces it should be free to use,
     * and the enumeration would silently be of a smaller set than asked for.
     * Runs after holes and before the state hash, so deduplication still sees
     * exactly the board that gets searched.  Under --clue_* a clue on its own
     * cell stays: the board keeps its orientation, and clue_apply then puts the
     * missing clues on their cells, inside the band or not, so no clue piece is
     * ever free for the band to place elsewhere. */
    if (g_stop_active) {
        for (int r = 0; r < PUZZLE_SIDE; r++) {
            for (int c = 0; c < PUZZLE_SIDE; c++) {
                if (cell_in_band_search(r, c) || cell_holds_home_clue(b, r, c)) continue;
                if (b->cell[r][c].piece_id != EMPTY_PIECE) {
                    board_unplace(b, r, c);
                    (*n_placed)--;
                }
            }
        }
    }
    return true;
}

/* FNV-1a over the cell contents (piece id + rotation; empty cells fold in a
 * sentinel).  Characterizes the post-holes initial board for deduplication. */
static uint64_t board_state_hash(const Board *b) {
    uint64_t h = 1469598103934665603ULL;
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &b->cell[r][c];
            uint32_t v = (o->piece_id == EMPTY_PIECE)
                         ? 0xFFFFFFFFu
                         : (((uint32_t)(uint16_t)o->piece_id << 2) | o->rotation);
            for (int k = 0; k < 4; k++) {
                h ^= (v >> (8 * k)) & 0xFFu;
                h *= 1099511628211ULL;
            }
        }
    }
    return h;
}

/* Exact equality of two boards' placements (piece + rotation per cell). */
static bool board_cells_equal(const Board *a, const Board *b) {
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *oa = &a->cell[r][c], *ob = &b->cell[r][c];
            if (oa->piece_id != ob->piece_id) return false;
            if (oa->piece_id != EMPTY_PIECE && oa->rotation != ob->rotation) return false;
        }
    }
    return true;
}

/* -- Resume identifier (--resume) ---------------------------------------------- *
 *
 * Under --resume every output.csv row is
 *
 *     config_id, score, IDENTIFIER, pos[256], rot[256]          (515 fields)
 *
 * and IDENTIFIER says where that record's exact search stood when the run
 * stopped, so a later run fed the file with --resume continues it from there.
 * Readers that take the last 512 fields (rank, viewer, diver, ender, finalizer,
 * ...) see an ordinary board with one more metadata field; rank --rescore
 * rewrites the row canonically and drops it.
 *
 * FORMAT bt1.  One CSV field without commas or spaces, for example
 *
 *     bt1;order=spiralout;reverse=0;rotate=0;early_release=60;frame_last=0;open=<64 hex>;start=<8 hex>;at=812.33.1020.7+
 *
 * "bt1", then ';'-separated items in any order, each key=value or the bare word
 * "done":
 *
 *   order, reverse, rotate, early_release, frame_last
 *       The run settings that shape the search tree, named and valued like
 *       their command-line flags (reverse and frame_last are 0 or 1;
 *       early_release is K, or R.C for --early_release R,C -- a dot, as the
 *       field holds no commas).  frame_last came later: a row without it was
 *       searched without --frame_last.  A resuming run must be
 *       given the same values; any difference is fatal at load and names the
 *       setting.  Settings that do not change the tree (--threads,
 *       --time_limit, --hall, --no_colour_count, --edge_supply, --best_n, ...) are not
 *       recorded and may change from run to run; the region before the
 *       position keeps the cuts that were in force when it was searched.  --hall only ever prunes subtrees holding no
 *       completion, so it cannot change what lies before a point.
 *   open=H
 *       The cells this record's search fills: 64 hex digits, digit i (counting
 *       from the left, from 0) covering cells 4i..4i+3, bit j (value 1<<j) for
 *       cell 4i+j.  Cells are numbered row*16+col in the CSV frame: row 0 at the
 *       bottom, before --rotate.  The START BOARD is the row's board with these
 *       cells emptied.  --holes and the clue flags are not applied to it again.
 *   start=X
 *       Checksum of the start board, 8 hex digits: 32-bit FNV-1a over cells
 *       0..255 in order, each cell's value -- piece*4 + its CSV rotation, or
 *       1024 when empty -- fed as two bytes, low byte first.  A row whose board
 *       was changed by another tool fails it and is copied through unsearched.
 *   at=PATH  or  at=PATH+
 *       Everything before PATH in the search order has been searched.  PATH is
 *       the pieces the search had placed on the start board, in the order it
 *       placed them, as '.'-separated decimals P*4+S (P the piece id, S its
 *       rotation as the CSV rot[] field writes it).  An empty PATH is the root.
 *       Without '+' the next run re-enters the node PATH leads to (where a
 *       --time_limit stop left it).  With '+' the subtree under PATH's last
 *       piece is finished as well (the stop after a released board or a
 *       solution), so the next run goes on with the candidate after it.
 *   done
 *       Instead of at=: the whole tree has been searched.  A done row is
 *       copied through unsearched.
 *   mode=schedule;breaks=K;spread=S;restarts=R;node_cap=N;isolated=I
 *       Optional (absent: the exact search).  A --break_mode schedule search,
 *       with its ceiling, its spread in thousandths, its restarts per record,
 *       its node cap per restart and whether its breaks were kept isolated
 *       (0 or 1); a resuming run must match all six.
 *       Unless done, three more keys say where it stands:
 *   restart=r;cap=c;nodes=n
 *       The restart that at= belongs to (restarts before it are finished),
 *       that restart's ceiling (its best completion's breaks minus one, or K)
 *       and the nodes it has spent, so its node cap ends it where one
 *       uninterrupted run would.  Its shuffle is keyed on start= and r, so
 *       the candidate lists, and with them at=, come out the same.
 *
 * The row's board is the best board over all runs, not the board at PATH: where
 * the search stands and what it has found are different things.
 *
 * WHAT THE FORMAT RELIES ON.  PATH only means something because the search tree
 * is a pure function of the start board and the settings above:
 *   - the next cell is pick_next_cell() over the sequence order_key() builds;
 *   - the candidates at a cell are its exact fits in ascending search-frame
 *     pid*4+spin (collect_candidates(); --resume requires --breaks 0, so no
 *     break candidate ever appears);
 *   - every prune is sound: it never cuts a completion, or a released board.
 * Changing any of these changes the tree, and old identifiers would point at
 * the wrong place: bump the version to bt2 and keep refusing other versions.
 *
 * COMPATIBILITY.  Writers always write every key.  A key added later must be
 * optional when read, its absence meaning the behaviour from before the key
 * existed, so that bt1 rows stay valid.  Unknown keys and versions are fatal:
 * an identifier this build cannot honour must not be resumed as if it could.
 */
#define RESUME_VERSION  "bt1"
#define RESUME_ID_MAX   4096   /* a full 256-entry path needs about 1.5 KB */
#define RESUME_EMPTY    1024   /* start= value of an empty cell */

typedef struct {
    int      order, reverse, rotate, early_release, frame_last;
    uint8_t  open[NUM_PIECES];      /* 1 = cell the search fills, CSV frame */
    uint32_t start;                 /* resume_start_sum() of the start board */
    bool     done;
    bool     after;                 /* at=PATH+ */
    int      n_path;
    uint16_t path[MAX_SEQ_LEN];     /* P*4+S, S the CSV rotation */
    /* mode=schedule (optional; absent = the exact search) */
    bool     sched;
    int      s_breaks, s_spread, s_restarts, s_isolated, s_restart, s_cap;
    unsigned long long s_node_cap, s_nodes;
} ResumeId;

/* The start= checksum of a board given as CSV pos[]/rot[] arrays. */
static uint32_t resume_start_sum(const int pos[NUM_PIECES], const int rot[NUM_PIECES]) {
    int cell[NUM_PIECES];
    for (int i = 0; i < NUM_PIECES; i++) cell[i] = RESUME_EMPTY;
    for (int p = 0; p < NUM_PIECES; p++)
        if (pos[p] >= 0 && pos[p] < NUM_PIECES) cell[pos[p]] = p * 4 + (rot[p] & 3);
    uint32_t h = 2166136261u;
    for (int i = 0; i < NUM_PIECES; i++) {
        h ^= (uint32_t)(cell[i] & 0xFF);        h *= 16777619u;
        h ^= (uint32_t)((cell[i] >> 8) & 0xFF); h *= 16777619u;
    }
    return h;
}

static int hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Parse an identifier.  Checks the syntax and the value ranges only; whether
 * its settings match this run is resume_settings_match()'s job. */
static bool resume_parse(const char *s, ResumeId *id, char *why, size_t why_sz) {
    memset(id, 0, sizeof(*id));
    size_t len = strlen(s);
    if (len >= RESUME_ID_MAX) {
        snprintf(why, why_sz, "resume identifier is %zu characters long", len);
        return false;
    }
    size_t vlen = strcspn(s, ";");
    if (vlen != strlen(RESUME_VERSION) || strncmp(s, RESUME_VERSION, vlen) != 0) {
        snprintf(why, why_sz, "resume identifier version '%.*s' is unknown; this build "
                 "reads %s", (int)(vlen < 16 ? vlen : 16), s, RESUME_VERSION);
        return false;
    }
    char buf[RESUME_ID_MAX];
    memcpy(buf, s, len + 1);
    enum { K_ORDER, K_REVERSE, K_ROTATE, K_EARLY, K_OPEN, K_START, K_STATE, K_FRAME,
           K_MODE, K_BREAKS, K_SPREAD, K_RESTARTS, K_NODECAP, K_ISOLATED, K_RESTART, K_CAP,
           K_NODES, K_N };
    static const char *const kname[K_N] = { "order", "reverse", "rotate",
                                            "early_release", "open", "start", "at|done",
                                            "frame_last", "mode", "breaks", "spread",
                                            "restarts", "node_cap", "isolated", "restart",
                                            "cap", "nodes" };
    bool seen[K_N] = { false };
    char *save = NULL;
    strtok_r(buf, ";", &save);                          /* the version */
    for (char *it = strtok_r(NULL, ";", &save); it; it = strtok_r(NULL, ";", &save)) {
        int k;
        char *val = strchr(it, '=');
        if (!val) {
            if (strcmp(it, "done") != 0) {
                snprintf(why, why_sz, "resume identifier item '%s' is not key=value", it);
                return false;
            }
            k = K_STATE; id->done = true;
        } else {
            *val++ = '\0';
            if      (!strcmp(it, "order"))         k = K_ORDER;
            else if (!strcmp(it, "reverse"))       k = K_REVERSE;
            else if (!strcmp(it, "rotate"))        k = K_ROTATE;
            else if (!strcmp(it, "early_release")) k = K_EARLY;
            else if (!strcmp(it, "open"))          k = K_OPEN;
            else if (!strcmp(it, "start"))         k = K_START;
            else if (!strcmp(it, "at"))            k = K_STATE;
            else if (!strcmp(it, "frame_last"))    k = K_FRAME;
            else if (!strcmp(it, "mode"))          k = K_MODE;
            else if (!strcmp(it, "breaks"))        k = K_BREAKS;
            else if (!strcmp(it, "spread"))        k = K_SPREAD;
            else if (!strcmp(it, "restarts"))      k = K_RESTARTS;
            else if (!strcmp(it, "node_cap"))      k = K_NODECAP;
            else if (!strcmp(it, "isolated"))      k = K_ISOLATED;
            else if (!strcmp(it, "restart"))       k = K_RESTART;
            else if (!strcmp(it, "cap"))           k = K_CAP;
            else if (!strcmp(it, "nodes"))         k = K_NODES;
            else {
                snprintf(why, why_sz, "resume identifier key '%s' is unknown to this build", it);
                return false;
            }
        }
        if (seen[k]) {
            snprintf(why, why_sz, "resume identifier repeats %s", kname[k]);
            return false;
        }
        seen[k] = true;
        char *end = NULL;
        long v;
        switch (k) {
        case K_ORDER:
            id->order = order_from_name(val);
            if (id->order < 0) { snprintf(why, why_sz, "resume identifier: unknown order '%s'", val); return false; }
            break;
        case K_EARLY:
            if (strchr(val, '.')) {                     /* R.C: a cell */
                long rr, cc = -1; char *e2 = NULL;
                errno = 0; rr = strtol(val, &end, 10);
                if (!errno && end != val && *end == '.') cc = strtol(end + 1, &e2, 10);
                if (errno || end == val || *end != '.' || e2 == end + 1 || *e2 ||
                    rr < 0 || rr >= PUZZLE_SIDE || cc < 0 || cc >= PUZZLE_SIDE) {
                    snprintf(why, why_sz, "resume identifier: bad early_release value '%s'", val);
                    return false;
                }
                id->early_release = RELEASE_CELL_CODE + (int)rr * PUZZLE_SIDE + (int)cc;
                break;
            }
            /* fall through */
        case K_REVERSE: case K_ROTATE: case K_FRAME:
            errno = 0; v = strtol(val, &end, 10);
            if (errno || end == val || *end ||
                v < 0 || v > (k == K_REVERSE || k == K_FRAME ? 1 : k == K_ROTATE ? 3 : NUM_PIECES)) {
                snprintf(why, why_sz, "resume identifier: bad %s value '%s'", kname[k], val);
                return false;
            }
            if (k == K_REVERSE) id->reverse = (int)v;
            else if (k == K_ROTATE) id->rotate = (int)v;
            else if (k == K_FRAME) id->frame_last = (int)v;
            else id->early_release = (int)v;
            break;
        case K_OPEN:
            if (strlen(val) != NUM_PIECES / 4) {
                snprintf(why, why_sz, "resume identifier: open= needs %d hex digits", NUM_PIECES / 4);
                return false;
            }
            for (int i = 0; i < NUM_PIECES / 4; i++) {
                int d = hex_digit(val[i]);
                if (d < 0) { snprintf(why, why_sz, "resume identifier: open= is not hex"); return false; }
                for (int j = 0; j < 4; j++) id->open[4 * i + j] = (uint8_t)((d >> j) & 1);
            }
            break;
        case K_START: {
            if (strlen(val) != 8) { snprintf(why, why_sz, "resume identifier: start= needs 8 hex digits"); return false; }
            uint32_t h = 0;
            for (int i = 0; i < 8; i++) {
                int d = hex_digit(val[i]);
                if (d < 0) { snprintf(why, why_sz, "resume identifier: start= is not hex"); return false; }
                h = (h << 4) | (uint32_t)d;
            }
            id->start = h;
            break;
        }
        case K_MODE:
            if (strcmp(val, "schedule") != 0) {
                snprintf(why, why_sz, "resume identifier: unknown mode '%s'", val);
                return false;
            }
            id->sched = true;
            break;
        case K_BREAKS: case K_SPREAD: case K_RESTARTS: case K_RESTART: case K_CAP:
        case K_NODECAP: case K_NODES: case K_ISOLATED: {
            errno = 0;
            unsigned long long u = strtoull(val, &end, 10);
            if (errno || end == val || *end || val[0] == '-' ||
                (k != K_NODECAP && k != K_NODES && u > 1000000ULL) ||
                (k == K_ISOLATED && u > 1)) {
                snprintf(why, why_sz, "resume identifier: bad %s value '%s'", kname[k], val);
                return false;
            }
            if      (k == K_BREAKS)   id->s_breaks   = (int)u;
            else if (k == K_SPREAD)   id->s_spread   = (int)u;
            else if (k == K_RESTARTS) id->s_restarts = (int)u;
            else if (k == K_RESTART)  id->s_restart  = (int)u;
            else if (k == K_CAP)      id->s_cap      = (int)u;
            else if (k == K_NODECAP)  id->s_node_cap = u;
            else if (k == K_ISOLATED) id->s_isolated = (int)u;
            else                      id->s_nodes    = u;
            break;
        }
        case K_STATE:
            if (id->done) break;
            {
                size_t n = strlen(val);
                if (n > 0 && val[n - 1] == '+') { id->after = true; val[--n] = '\0'; }
                if (id->after && n == 0) {
                    snprintf(why, why_sz, "resume identifier: at=+ has no path");
                    return false;
                }
                for (char *p = val; *p; ) {
                    if (id->n_path >= MAX_SEQ_LEN) { snprintf(why, why_sz, "resume identifier: path too long"); return false; }
                    errno = 0; v = strtol(p, &end, 10);
                    if (errno || end == p || v < 0 || v >= 4 * NUM_PIECES || (*end && *end != '.') ||
                        (*end == '.' && end[1] == '\0')) {
                        snprintf(why, why_sz, "resume identifier: bad path entry at '%.12s'", p);
                        return false;
                    }
                    id->path[id->n_path++] = (uint16_t)v;
                    p = *end ? end + 1 : end;
                }
            }
            break;
        }
    }
    for (int k = 0; k < K_N; k++) {
        bool needed = k < K_FRAME ||                    /* frame_last: optional */
                      (id->sched && k >= K_BREAKS && k <= K_ISOLATED) ||
                      (id->sched && !id->done && k >= K_RESTART);
        if (!seen[k] && needed) {
            snprintf(why, why_sz, "resume identifier lacks %s", kname[k]);
            return false;
        }
        if (seen[k] && !id->sched && k > K_MODE) {
            snprintf(why, why_sz, "resume identifier has %s but no mode=schedule", kname[k]);
            return false;
        }
    }
    if (id->sched && !id->done &&
        (id->s_restart >= id->s_restarts || id->s_cap > id->s_breaks)) {
        snprintf(why, why_sz, "resume identifier: restart=%d of %d, cap=%d of breaks=%d",
                 id->s_restart, id->s_restarts, id->s_cap, id->s_breaks);
        return false;
    }
    int n_open = 0;
    for (int i = 0; i < NUM_PIECES; i++) n_open += id->open[i];
    if (id->n_path > n_open) {
        snprintf(why, why_sz, "resume identifier: a %d-piece path for %d open cells",
                 id->n_path, n_open);
        return false;
    }
    return true;
}

/* Does an identifier's tree match this run's?  On a mismatch, says which flag. */
static bool resume_settings_match(const ResumeId *id, char *why, size_t why_sz) {
    if (id->order != (int)g_order_mode)
        snprintf(why, why_sz, "it was searched with --order %s, this run has --order %s",
                 order_name((OrderMode)id->order), order_name(g_order_mode));
    else if (id->reverse != (int)g_reverse)
        snprintf(why, why_sz, "it was searched %s --reverse, this run %s",
                 id->reverse ? "with" : "without", g_reverse ? "has it" : "does not");
    else if (id->rotate != g_rotation)
        snprintf(why, why_sz, "it was searched with --rotate %d, this run has --rotate %d",
                 id->rotate, g_rotation);
    else if (id->early_release != release_code()) {
        char a[16], b[16];
        release_text(id->early_release, a, sizeof(a));
        release_text(release_code(), b, sizeof(b));
        snprintf(why, why_sz, "it was searched with --early_release %s, this run has "
                 "--early_release %s", a, b);
    }
    else if (id->frame_last != (int)g_frame_last)
        snprintf(why, why_sz, "it was searched %s --frame_last, this run %s",
                 id->frame_last ? "with" : "without", g_frame_last ? "has it" : "does not");
    else if (id->sched != (g_break_mode == BREAK_SCHEDULE))
        snprintf(why, why_sz, "it was searched %s --break_mode schedule, this run %s",
                 id->sched ? "with" : "without",
                 g_break_mode == BREAK_SCHEDULE ? "has it" : "does not");
    else if (id->sched && id->s_breaks != g_max_mismatch)
        snprintf(why, why_sz, "it was searched with --breaks %d, this run has --breaks %d",
                 id->s_breaks, g_max_mismatch);
    else if (id->sched && id->s_restarts != g_sched_restarts)
        snprintf(why, why_sz, "it was searched with --restarts %d, this run has --restarts %d",
                 id->s_restarts, g_sched_restarts);
    else if (id->sched && id->s_spread != g_sched_spread_milli)
        snprintf(why, why_sz, "it was searched with spread %.3f, this run has %.3f "
                 "(E555_SCHED_SPREAD)", id->s_spread / 1000.0, g_sched_spread_milli / 1000.0);
    else if (id->sched && id->s_isolated != (int)g_sched_isolated)
        snprintf(why, why_sz, "it was searched with isolated breaks %s, this run %s "
                 "(E555_SCHED_ISOLATED)", id->s_isolated ? "on" : "off",
                 g_sched_isolated ? "has them on" : "has them off");
    else if (id->sched && id->s_node_cap != g_sched_nodes)
        snprintf(why, why_sz, "it was searched with %llu nodes per restart, this build "
                 "has %llu (SC_NODES)", id->s_node_cap, g_sched_nodes);
    else
        return true;
    return false;
}

/* Write an identifier for this run's settings.  `path` holds CSV keys; NULL
 * (or done) writes "done".  Under --break_mode schedule, `rc` (when not done)
 * gives the restart, ceiling and nodes the path belongs to. */
static void resume_format(char *out, size_t cap, const uint8_t open[NUM_PIECES],
                          uint32_t start, bool done, const uint16_t *path,
                          int n_path, bool after, const ResumeCursor *rc) {
    size_t off = 0;
    char rel[16];
    release_text(release_code(), rel, sizeof(rel));
    for (char *q = rel; *q; q++) if (*q == ',') *q = '.';    /* no commas in a CSV field */
    appendf(out, cap, &off, "%s;order=%s;reverse=%d;rotate=%d;early_release=%s;"
            "frame_last=%d;", RESUME_VERSION, order_name(g_order_mode),
            g_reverse ? 1 : 0, g_rotation, rel, g_frame_last ? 1 : 0);
    if (g_break_mode == BREAK_SCHEDULE) {
        appendf(out, cap, &off, "mode=schedule;breaks=%d;spread=%d;restarts=%d;"
                "node_cap=%llu;isolated=%d;", g_max_mismatch, g_sched_spread_milli,
                g_sched_restarts, g_sched_nodes, g_sched_isolated ? 1 : 0);
        if (!done && path && rc)
            appendf(out, cap, &off, "restart=%d;cap=%d;nodes=%llu;",
                    rc->s_restart, rc->s_cap, rc->s_nodes);
    }
    appendf(out, cap, &off, "open=");
    for (int i = 0; i < NUM_PIECES / 4; i++) {
        int d = 0;
        for (int j = 0; j < 4; j++) d |= open[4 * i + j] << j;
        appendf(out, cap, &off, "%x", d);
    }
    appendf(out, cap, &off, ";start=%08x;", start);
    if (done || !path) { appendf(out, cap, &off, "done"); return; }
    appendf(out, cap, &off, "at=");
    for (int j = 0; j < n_path; j++)
        appendf(out, cap, &off, j ? ".%u" : "%u", (unsigned)path[j]);
    if (after) appendf(out, cap, &off, "+");
}

/* Set a cursor up from an identifier (NULL: a fresh search from the root). */
static void resume_cursor_init(ResumeCursor *rc, const ResumeId *id) {
    memset(rc, 0, sizeof(*rc));
    if (!id) return;
    rc->n_in = id->n_path;
    for (int j = 0; j < id->n_path; j++)
        rc->in[j] = (uint16_t)((id->path[j] & ~3u) | ((id->path[j] + g_rotation) & 3u));
    rc->in_after = id->after;
    rc->following = id->n_path > 0;
}

/* Record where the search stopped, once: the pieces on the current DFS path
 * rem[0..pos), and whether the subtree under the last one is finished.  A stop
 * that comes while the input path is still being re-placed leaves the input
 * position as it was, so a run that ends that early loses nothing. */
static void resume_capture(ResumeCursor *rc, const Board *b, const Cell *rem,
                           int pos, bool after) {
    if (!rc || rc->captured) return;
    rc->captured = true;
    if (rc->following) {
        rc->n_out = rc->n_in;
        for (int j = 0; j < rc->n_in; j++)
            rc->out[j] = (uint16_t)((rc->in[j] & ~3u) | ((rc->in[j] - g_rotation) & 3u));
        rc->out_after = rc->in_after;
        return;
    }
    rc->n_out = pos;
    for (int j = 0; j < pos; j++) {
        const Oriented *o = &b->cell[(int)rem[j].row][(int)rem[j].col];
        rc->out[j] = (uint16_t)((int)o->piece_id * 4 + (((int)o->rotation - g_rotation) & 3));
    }
    rc->out_after = after;
}

/* -- Board printing ----------------------------------------------------------- */

/*
 * ASCII board.  Mismatched internal edges between two placed pieces are marked
 * with '$':
 *   - a horizontal mismatch (left/right neighbours) replaces the vertical '|'
 *     separator between the two cells with '$';
 *   - a vertical mismatch (up/down neighbours) replaces the '------' border
 *     segment between the two cells with '$$$$$$'.
 * Matched edges and frame edges keep the normal '|' / '-' characters.
 */
static void print_board_ascii(FILE *f, const Board *b, const char *title) {
    if (title && title[0]) fprintf(f, "\n%s\n", title);
    fprintf(f, "\n         ");
    for (int c = 0; c < PUZZLE_SIDE; c++) fprintf(f, " (%2d) ", c+1);
    fprintf(f, "\n         ");
    for (int c = 0; c < PUZZLE_SIDE; c++) fprintf(f, "+------");
    fprintf(f, "+\n");
    for (int r = PUZZLE_SIDE-1; r >= 0; r--) {
        fprintf(f, "  (%2d)   ", r+1);
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            /* separator to the left of cell c: '$' if it breaks a placed pair */
            char sep = '|';
            if (c > 0) {
                const Oriented *l = &b->cell[r][c-1], *o = &b->cell[r][c];
                if (l->piece_id != EMPTY_PIECE && o->piece_id != EMPTY_PIECE &&
                    l->right != o->left) sep = '$';
            }
            fprintf(f, "%c", sep);
            const Oriented *o = &b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) fprintf(f, " ***  ");
            else fprintf(f, "%3u:%1u ", (unsigned)((int)o->piece_id + 1),
                         (unsigned)o->rotation);
        }
        fprintf(f, "|\n         ");
        /* border line below row r: '$$$$$$' under a broken vertical pair (r,r-1) */
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            fprintf(f, "+");
            bool vbreak = false;
            if (r > 0) {
                const Oriented *o = &b->cell[r][c], *d = &b->cell[r-1][c];
                if (o->piece_id != EMPTY_PIECE && d->piece_id != EMPTY_PIECE &&
                    o->bottom != d->top) vbreak = true;
            }
            fprintf(f, vbreak ? "$$$$$$" : "------");
        }
        fprintf(f, "+\n");
    }
    fprintf(f, "\n");
}

/* -- Placement validation ----------------------------------------------------- */

typedef enum {
    FIT_OK=0,
    FIT_REJECT_ZERO_RULE,
    FIT_REJECT_LEFT,
    FIT_REJECT_BOTTOM,
    FIT_REJECT_TOP,
    FIT_REJECT_RIGHT
} FitResult;

static bool frame_zero_rule_ok(int row, int col, const Oriented *o) {
    if ((row == PUZZLE_SIDE-1) != (o->top    == 0)) return false;
    if ((col == PUZZLE_SIDE-1) != (o->right  == 0)) return false;
    if ((row == 0)             != (o->bottom == 0)) return false;
    if ((col == 0)             != (o->left   == 0)) return false;
    return true;
}

#if defined(VERIFY_INDEX) || defined(VERIFY_BREAKCOUNT)
/*
 * Mismatch-aware fit, one candidate at a time: the number of *broken internal
 * edges* placing `o` at (row,col) would create against ALREADY-PLACED
 * neighbours, or -1 if the gray-0 frame rule is violated (a hard structural
 * reject, never a mismatch).
 *
 * This is the REFERENCE implementation.  The search itself no longer calls it:
 * cell_fit_masks() and break_class_masks() compute the same number for all 1024
 * orientations at once, in word arithmetic, and the -1 case cannot arise there
 * because the candidates come from the cell-base bitset, which IS the frame
 * rule.  It survives as the oracle the VERIFY_ builds check that arithmetic
 * against, so it must stay a literal transcription of the definition.
 */
static int piece_break_count(const Board *b, int row, int col, const Oriented *o) {
    if (!frame_zero_rule_ok(row, col, o)) return -1;
    int breaks = 0;
    if (col > 0) {
        const Oriented *n = &b->cell[row][col-1];
        if (n->piece_id != EMPTY_PIECE && n->right != o->left) breaks++;
    }
    if (row > 0) {
        const Oriented *n = &b->cell[row-1][col];
        if (n->piece_id != EMPTY_PIECE && n->top != o->bottom) breaks++;
    }
    if (row < PUZZLE_SIDE-1) {
        const Oriented *n = &b->cell[row+1][col];
        if (n->piece_id != EMPTY_PIECE && n->bottom != o->top) breaks++;
    }
    if (col < PUZZLE_SIDE-1) {
        const Oriented *n = &b->cell[row][col+1];
        if (n->piece_id != EMPTY_PIECE && n->left != o->right) breaks++;
    }
    return breaks;
}
#endif  /* VERIFY_INDEX || VERIFY_BREAKCOUNT */

/* -- bitset forward-checking engine ---------------------------------------- */
/*
 * Orientation bitsets: bit index = pid*4 + spin over all 1024 (piece,rotation)
 * placements.  Two static tables are built once after the seed loads:
 *   g_fit_side[s][k] = orientations whose side s (0=top,1=right,2=bottom,3=left)
 *                      shows color k;
 *   g_cellbase_cls[k] = orientations satisfying the gray-0 frame rule in cell
 *                      class k, one of the nine (row, column) edge cases;
 *                      (this implicitly encodes the inner/edge/corner type).
 * The per-search FcState then keeps, for every EMPTY cell, the AND of its base
 * mask with the fit masks demanded by its already-placed neighbours (nbmask),
 * plus a mask of the orientations of still-unused pieces (unused4).  The exact-
 * fit domain of a cell is nbmask & unused4: candidate enumeration, MRV counts,
 * and empty-domain cutoffs all become a few dozen word operations.  Break
 * placements are classified from the same masks (break_class_masks) only when
 * a mode wants them.
 */

#define OMASK_WORDS ((NUM_PIECES * 4 + 63) / 64)
#define CELL_WORDS  ((NUM_PIECES + 63) / 64)   /* one bit per board cell */

typedef struct { uint64_t w[OMASK_WORDS]; } OMask;

static OMask g_fit_side[4][NUM_COLORS];

/*
 * The gray-0 frame rule reads the cell only through whether its row and its
 * column are the first, the last, or neither, so g_cellbase has exactly NINE
 * distinct values on a 16x16 board.  Keeping the nine instead of 256 copies
 * leaves the table the hot break scans read at about 1.1 kB -- L1 resident --
 * instead of 32 kB, and build_fit_index() asserts the nine really do reproduce
 * frame_zero_rule_ok() at every cell before anything relies on it.
 */
#define CELL_CLASSES 9
static OMask g_cellbase_cls[CELL_CLASSES];


static inline int cell_class(int row, int col) {
    return ((row == 0) ? 1 : (row == PUZZLE_SIDE-1) ? 2 : 0) * 3
         + ((col == 0) ? 1 : (col == PUZZLE_SIDE-1) ? 2 : 0);
}
static inline const OMask *cellbase(int row, int col) {
    return &g_cellbase_cls[cell_class(row, col)];
}

static inline void omask_set(OMask *m, int bit) { m->w[bit >> 6] |= 1ULL << (bit & 63); }
static inline void omask_and(OMask *dst, const OMask *src) {
    for (int i = 0; i < OMASK_WORDS; i++) dst->w[i] &= src->w[i];
}
static inline int omask_popcount(const OMask *m) {
    int n = 0;
    for (int i = 0; i < OMASK_WORDS; i++) n += __builtin_popcountll(m->w[i]);
    return n;
}

static void build_fit_index(void) {
    memset(g_fit_side, 0, sizeof(g_fit_side));
    memset(g_cellbase_cls, 0, sizeof(g_cellbase_cls));
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        for (int spin = 0; spin < 4; spin++) {
            if ((g_piece_spin_mask[pid] & (1u << spin)) == 0) continue;
            Oriented o = make_oriented(pid, spin);
            int bit = pid * 4 + spin;
            omask_set(&g_fit_side[0][o.top],    bit);
            omask_set(&g_fit_side[1][o.right],  bit);
            omask_set(&g_fit_side[2][o.bottom], bit);
            omask_set(&g_fit_side[3][o.left],   bit);
            for (int r = 0; r < PUZZLE_SIDE; r++)
                for (int c = 0; c < PUZZLE_SIDE; c++)
                    if (frame_zero_rule_ok(r, c, &o))
                        omask_set(&g_cellbase_cls[cell_class(r, c)], bit);
        }
    }

    /* The nine classes are only sound if they agree with the predicate at every
     * cell.  Prove it once here rather than assume it in three hot loops. */
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        for (int spin = 0; spin < 4; spin++) {
            if ((g_piece_spin_mask[pid] & (1u << spin)) == 0) continue;
            Oriented o = make_oriented(pid, spin);
            int bit = pid * 4 + spin;
            for (int r = 0; r < PUZZLE_SIDE; r++)
                for (int c = 0; c < PUZZLE_SIDE; c++) {
                    bool want = frame_zero_rule_ok(r, c, &o);
                    bool have = (cellbase(r, c)->w[bit >> 6] >> (bit & 63)) & 1ULL;
                    if (want != have)
                        fatal("internal error: cell class %d disagrees with the frame "
                              "rule at (r=%d,c=%d) for pid=%d spin=%d",
                              cell_class(r, c), r, c, pid, spin);
                }
        }
    }

}

/* Per-search forward-checking state: the exact-fit masks of the empty cells,
 * plus the remaining colour and type demand, all kept incrementally. */
typedef struct {
    OMask nbmask[PUZZLE_SIDE][PUZZLE_SIDE];
    OMask unused4;
    uint16_t dom_count[PUZZLE_SIDE][PUZZLE_SIDE];
    /* Frame-legal orientations of unused pieces per cell class,
     * popcount(g_cellbase_cls[k] & unused4): nine counters that move only with
     * the pool.  "Placements here breaking at least one edge" is then
     * base_avail[class] - dom_count[r][c], an O(1) MRV break count. */
    int32_t base_avail[CELL_CLASSES];
    /* The empty cells as row*16+col, with each cell's index into the list, so
     * a removal is a swap with the last entry (readers only accumulate over it,
     * so the order does not matter).  Place and unplace touch only these. */
    uint8_t empty_list[NUM_PIECES];
    uint8_t empty_pos[NUM_PIECES];
    int16_t n_empty;
    /* The frontier: empty cells with a placed neighbour.  Any other empty cell
     * can take every unused piece of its type (base_avail, never zero), so only
     * frontier domains move on place/unplace; fc_exact_count() answers for the
     * rest.  need_cols[cell] is the colours its placed neighbours demand and
     * col_bits[x] the frontier cells demanding x, so fc_adjust_piece_support()
     * walks only the cells demanding one of the piece's four colours.
     * fc_compute_cell() keeps it all current. */
    uint64_t fr_bits[CELL_WORDS];                 /* the frontier, one bit per cell */
    uint64_t col_bits[NUM_COLORS][CELL_WORDS];    /* frontier cells demanding colour x */
    uint32_t need_cols[NUM_PIECES];
    int16_t zero_domains;       /* empty cells with no exact-fit orientation */
    int16_t required_color[NUM_COLORS];
    int16_t need_type[3];
} FcState;

#define DOM_PLACED UINT16_MAX

_Static_assert(NUM_PIECES <= 256, "the empty-cell list stores a cell index in a uint8_t");

static inline void fc_empty_add(FcState *fc, int r, int c) {
    int cell = r * PUZZLE_SIDE + c;
    fc->empty_pos[cell] = (uint8_t)fc->n_empty;
    fc->empty_list[fc->n_empty++] = (uint8_t)cell;
}

static inline void fc_empty_remove(FcState *fc, int r, int c) {
    int cell = r * PUZZLE_SIDE + c;
    int at   = fc->empty_pos[cell];
    int last = fc->empty_list[--fc->n_empty];
    fc->empty_list[at]  = (uint8_t)last;
    fc->empty_pos[last] = (uint8_t)at;
}

static inline bool fc_fr_in(const FcState *fc, int cell) {
    return (fc->fr_bits[cell >> 6] >> (cell & 63)) & 1ULL;
}

/* Set a frontier cell's demanded colours, moving its bit between col_bits
 * sets; need 0 with in == false takes it off the frontier. */
static inline void fc_fr_set(FcState *fc, int cell, bool in, uint32_t need) {
    const int w = cell >> 6;
    const uint64_t bit = 1ULL << (cell & 63);
    uint32_t old = fc_fr_in(fc, cell) ? fc->need_cols[cell] : 0;
    if (in) fc->fr_bits[w] |= bit; else fc->fr_bits[w] &= ~bit;
    if (!in) need = 0;
    fc->need_cols[cell] = need;
    for (uint32_t gone = old & ~need; gone; gone &= gone - 1)
        fc->col_bits[__builtin_ctz(gone)][w] &= ~bit;
    for (uint32_t added = need & ~old; added; added &= added - 1)
        fc->col_bits[__builtin_ctz(added)][w] |= bit;
}


static const int g_dr[4] = { 1, 0,-1, 0 };
static const int g_dc[4] = { 0, 1, 0,-1 };

/* Direction is from the empty cell toward its placed neighbour. */
static inline int nb_edge_toward(const Oriented *nb, int dir_from_empty) {
    switch (dir_from_empty) {
        case 0: return nb->bottom;
        case 1: return nb->left;
        case 2: return nb->top;
        case 3: return nb->right;
        default: return -1;
    }
}

/* Edge of a newly placed piece facing direction dir. */
static inline int own_edge_toward(const Oriented *o, int dir) {
    switch (dir) {
        case 0: return o->top;
        case 1: return o->right;
        case 2: return o->bottom;
        case 3: return o->left;
        default: return -1;
    }
}

static inline int omask_intersection_count(const OMask *a, const OMask *b) {
    int n = 0;
    for (int i = 0; i < OMASK_WORDS; i++)
        n += __builtin_popcountll(a->w[i] & b->w[i]);
    return n;
}

static void fc_compute_cell(const Board *b, FcState *fc, int r, int c) {
    uint16_t old = fc->dom_count[r][c];
    if (old != DOM_PLACED && old == 0) fc->zero_domains--;

    /* Whole-mask operations on purpose: 16 words are two AVX-512 registers, and
     * a word-by-word loop over the words the class can use measured slower. */
    OMask m = *cellbase(r, c);
    uint32_t need = 0;
    bool placed_nb = false;
    if (r+1 < PUZZLE_SIDE) {
        const Oriented *nb = &b->cell[r+1][c];
        if (nb->piece_id != EMPTY_PIECE) {
            omask_and(&m, &g_fit_side[0][nb->bottom]);
            need |= 1u << nb->bottom;
            placed_nb = true;
        }
    }
    if (c+1 < PUZZLE_SIDE) {
        const Oriented *nb = &b->cell[r][c+1];
        if (nb->piece_id != EMPTY_PIECE) {
            omask_and(&m, &g_fit_side[1][nb->left]);
            need |= 1u << nb->left;
            placed_nb = true;
        }
    }
    if (r > 0) {
        const Oriented *nb = &b->cell[r-1][c];
        if (nb->piece_id != EMPTY_PIECE) {
            omask_and(&m, &g_fit_side[2][nb->top]);
            need |= 1u << nb->top;
            placed_nb = true;
        }
    }
    if (c > 0) {
        const Oriented *nb = &b->cell[r][c-1];
        if (nb->piece_id != EMPTY_PIECE) {
            omask_and(&m, &g_fit_side[3][nb->right]);
            need |= 1u << nb->right;
            placed_nb = true;
        }
    }
    fc->nbmask[r][c] = m;
    int n = omask_intersection_count(&m, &fc->unused4);
    fc->dom_count[r][c] = (uint16_t)n;
    if (n == 0) fc->zero_domains++;

    /* Frontier membership and demanded colours follow the placed neighbours. */
    fc_fr_set(fc, r * PUZZLE_SIDE + c, placed_nb, need);
}

#if defined(VERIFY_INDEX) || defined(VERIFY_AVAIL)
static void fc_verify_state(const Board *b, const FcState *fc, const char *where);
#else
#define fc_verify_state(b,fc,where) ((void)0)
#endif

static void fc_init(FcState *fc, const Board *b) {
    memset(fc, 0, sizeof(*fc));
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            fc->dom_count[r][c] = DOM_PLACED;
    for (int pid = 0; pid < NUM_PIECES; pid++)
        if (!used_test(b->used, pid))
            fc->unused4.w[(pid * 4) >> 6] |=
                (uint64_t)g_piece_spin_mask[pid] << ((pid * 4) & 63);
    for (int k = 0; k < CELL_CLASSES; k++) {
        OMask m = g_cellbase_cls[k];
        omask_and(&m, &fc->unused4);
        fc->base_avail[k] = omask_popcount(&m);
    }

    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (b->cell[r][c].piece_id != EMPTY_PIECE) continue;
            fc_empty_add(fc, r, c);
            fc_compute_cell(b, fc, r, c);
            fc->need_type[cell_frame_degree(r, c)]++;
            for (int dir = 0; dir < 4; dir++) {
                int nr = r + g_dr[dir], nc = c + g_dc[dir];
                if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE) {
                    fc->required_color[0]++;
                } else {
                    const Oriented *nb = &b->cell[nr][nc];
                    if (nb->piece_id != EMPTY_PIECE)
                        fc->required_color[nb_edge_toward(nb, dir)]++;
                }
            }
        }
    }
    fc_verify_state(b, fc, "fc_init");
}

/* Removing or restoring one piece changes every exact domain only in the one
 * 64-bit word containing that piece's four orientation bits.  Maintaining the
 * counts this way makes MRV O(cells), not O(cells*16 words), and gives a global
 * zero-domain forward check essentially for free. */
static inline void fc_adjust_piece_support(FcState *fc, int pid, int sign) {
    int wi = (pid * 4) >> 6;
    uint64_t bits = (uint64_t)g_piece_spin_mask[pid] << ((pid * 4) & 63);

    /* One piece occupies one word of the orientation bitset, so the nine class
     * counters move by nine popcounts of that single word -- the same place, and
     * the same sign, as the per-cell domain counts below. */
    for (int k = 0; k < CELL_CLASSES; k++)
        fc->base_avail[k] += sign * __builtin_popcountll(g_cellbase_cls[k].w[wi] & bits);

    /* Only frontier cells: off it a domain is base_avail[class], moved above.
     * And only those demanding one of the piece's colours -- any other demands
     * a colour it lacks.  The frontier holds empty cells only, so none reads
     * DOM_PLACED; the cell dfs_unplace() restores joins it in fc_compute_cell(). */
    const uint32_t lacks = ~g_piece_cols[pid];
    uint64_t cand[CELL_WORDS] = {0};
    for (uint32_t pc = g_piece_cols[pid]; pc; pc &= pc - 1) {
        const uint64_t *cb = fc->col_bits[__builtin_ctz(pc)];
        for (int w = 0; w < CELL_WORDS; w++) cand[w] |= cb[w];
    }
    for (int w = 0; w < CELL_WORDS; w++)
    for (uint64_t m = cand[w]; m; m &= m - 1) {
        int cell = w * 64 + __builtin_ctzll(m);
        if (fc->need_cols[cell] & lacks) continue;  /* piece lacks a demanded colour */
        int r = cell / PUZZLE_SIDE, c = cell % PUZZLE_SIDE;
        uint16_t old = fc->dom_count[r][c];
        int delta = __builtin_popcountll(fc->nbmask[r][c].w[wi] & bits);
        if (delta == 0) continue;
        int next = (int)old + sign * delta;
        if (next < 0 || next > NUM_PIECES * 4)
            fatal("FC domain-count corruption at (r=%d,c=%d): %u %+d",
                  r, c, (unsigned)old, sign * delta);
        if (old == 0) fc->zero_domains--;
        fc->dom_count[r][c] = (uint16_t)next;
        if (next == 0) fc->zero_domains++;
    }
}

#if defined(VERIFY_INDEX) || defined(VERIFY_AVAIL)
static void fc_verify_state(const Board *b, const FcState *fc, const char *where) {
    int zeros = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (b->cell[r][c].piece_id != EMPTY_PIECE) {
                if (fc->dom_count[r][c] != DOM_PLACED)
                    fatal("%s: placed cell (%d,%d) has domain count %u", where, r, c,
                          (unsigned)fc->dom_count[r][c]);
                continue;
            }
            int n = omask_intersection_count(&fc->nbmask[r][c], &fc->unused4);
            int cell = r * PUZZLE_SIDE + c;
            bool placed_nb = false;
            uint32_t need = 0;
            for (int dir = 0; dir < 4; dir++) {
                int nr = r + g_dr[dir], nc = c + g_dc[dir];
                if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE) continue;
                const Oriented *nb = &b->cell[nr][nc];
                if (nb->piece_id == EMPTY_PIECE) continue;
                placed_nb = true;
                need |= 1u << nb_edge_toward(nb, dir);
            }
            const bool in = fc_fr_in(fc, cell);
            if (placed_nb != in)
                fatal("%s: (%d,%d) frontier flag %d but placed neighbours %d", where,
                      r, c, (int)in, (int)placed_nb);
            if (in && need != fc->need_cols[cell])
                fatal("%s: (%d,%d) need_cols cached=%#x actual=%#x", where, r, c,
                      (unsigned)fc->need_cols[cell], (unsigned)need);
            /* Off the frontier dom_count is left stale on purpose and the domain
             * is base_avail[class]; what a reader sees is fc_exact_count(). */
            int cached = in ? (int)fc->dom_count[r][c]
                                         : fc->base_avail[cell_class(r, c)];
            if (n != cached)
                fatal("%s: domain count (%d,%d) cached=%d actual=%d (frontier %d)",
                      where, r, c, cached, n, (int)in);
            if (n == 0) zeros++;
        }
    }
    if (zeros != fc->zero_domains)
        fatal("%s: zero_domains cached=%d actual=%d", where, fc->zero_domains, zeros);
    for (int k = 0; k < CELL_CLASSES; k++) {
        OMask m = g_cellbase_cls[k];
        omask_and(&m, &fc->unused4);
        int n = omask_popcount(&m);
        if (n != fc->base_avail[k])
            fatal("%s: base_avail[%d] cached=%d actual=%d", where, k,
                  fc->base_avail[k], n);
    }

    /* The empty-cell list must hold every empty cell exactly once, and its
     * position index must point back at the entry, or the swap-remove drops a
     * cell out of every future domain update without anything else noticing. */
    {
        int seen[NUM_PIECES];
        memset(seen, 0, sizeof(seen));
        for (int i = 0; i < fc->n_empty; i++) {
            int cell = fc->empty_list[i];
            if (seen[cell]++)
                fatal("%s: cell %d appears twice in the empty list", where, cell);
            if (fc->empty_pos[cell] != i)
                fatal("%s: empty_pos[%d]=%u but it sits at %d", where, cell,
                      (unsigned)fc->empty_pos[cell], i);
        }
        int n_empty = 0;
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int c = 0; c < PUZZLE_SIDE; c++)
                if (b->cell[r][c].piece_id == EMPTY_PIECE) {
                    n_empty++;
                    if (!seen[r * PUZZLE_SIDE + c])
                        fatal("%s: empty cell (%d,%d) missing from the list",
                              where, r, c);
                }
        if (n_empty != fc->n_empty)
            fatal("%s: empty list holds %d cells, board has %d", where,
                  (int)fc->n_empty, n_empty);
    }

    /* Placed cells are off the frontier, and every colour set holds exactly the
     * frontier cells demanding that colour, or a cell silently stops receiving
     * domain updates for the pieces that carry it. */
    for (int cell = 0; cell < NUM_PIECES; cell++) {
        const bool in = fc_fr_in(fc, cell);
        if (in && b->cell[cell / PUZZLE_SIDE][cell % PUZZLE_SIDE].piece_id != EMPTY_PIECE)
            fatal("%s: placed cell %d is on the frontier", where, cell);
        for (int x = 0; x < NUM_COLORS; x++) {
            bool want = in && ((fc->need_cols[cell] >> x) & 1u);
            bool have = (fc->col_bits[x][cell >> 6] >> (cell & 63)) & 1ULL;
            if (want != have)
                fatal("%s: col_bits[%d] has cell %d = %d, expected %d", where, x,
                      cell, (int)have, (int)want);
        }
    }
}
#endif

static inline void fc_refresh_neighbors(const Board *b, FcState *fc, int r, int c) {
    if (r+1 < PUZZLE_SIDE && b->cell[r+1][c].piece_id == EMPTY_PIECE) fc_compute_cell(b, fc, r+1, c);
    if (c+1 < PUZZLE_SIDE && b->cell[r][c+1].piece_id == EMPTY_PIECE) fc_compute_cell(b, fc, r, c+1);
    if (r > 0             && b->cell[r-1][c].piece_id == EMPTY_PIECE) fc_compute_cell(b, fc, r-1, c);
    if (c > 0             && b->cell[r][c-1].piece_id == EMPTY_PIECE) fc_compute_cell(b, fc, r, c-1);
}

/* DFS-side place/unplace: keep board, domains, availability and colour demand
 * in lockstep.  The demand update touches only the four incident edges. */
static inline void dfs_place(Board *b, FcState *fc, int r, int c, int pid, int spin) {
    const Oriented *o = &g_oriented[pid][spin & 3];

    if (fc->dom_count[r][c] == 0) fc->zero_domains--;
    fc->dom_count[r][c] = DOM_PLACED;
    fc_empty_remove(fc, r, c);
    fc_fr_set(fc, r * PUZZLE_SIDE + c, false, 0);

    fc->need_type[cell_frame_degree(r, c)]--;
    for (int dir = 0; dir < 4; dir++) {
        int nr = r + g_dr[dir], nc = c + g_dc[dir];
        if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE) {
            fc->required_color[0]--;          /* remove this empty border demand */
        } else {
            const Oriented *nb = &b->cell[nr][nc];
            if (nb->piece_id != EMPTY_PIECE)
                fc->required_color[nb_edge_toward(nb, dir)]--;
        }
    }

    board_place(b, r, c, pid, spin);
    fc->unused4.w[(pid * 4) >> 6] &= ~(0xFULL << ((pid * 4) & 63));
    fc_adjust_piece_support(fc, pid, -1);

    for (int dir = 0; dir < 4; dir++) {
        int nr = r + g_dr[dir], nc = c + g_dc[dir];
        if (nr >= 0 && nr < PUZZLE_SIDE && nc >= 0 && nc < PUZZLE_SIDE &&
            b->cell[nr][nc].piece_id == EMPTY_PIECE)
            fc->required_color[own_edge_toward(o, dir)]++;
    }
    fc_refresh_neighbors(b, fc, r, c);
    fc_verify_state(b, fc, "dfs_place");
}

static inline void dfs_unplace(Board *b, FcState *fc, int r, int c) {
    Oriented o = b->cell[r][c];
    int pid = (int)o.piece_id;

    for (int dir = 0; dir < 4; dir++) {
        int nr = r + g_dr[dir], nc = c + g_dc[dir];
        if (nr >= 0 && nr < PUZZLE_SIDE && nc >= 0 && nc < PUZZLE_SIDE &&
            b->cell[nr][nc].piece_id == EMPTY_PIECE)
            fc->required_color[own_edge_toward(&o, dir)]--;
    }

    board_unplace(b, r, c);
    fc_empty_add(fc, r, c);
    if (pid >= 0)
        fc->unused4.w[(pid * 4) >> 6] |=
            (uint64_t)g_piece_spin_mask[pid] << ((pid * 4) & 63);
    if (pid >= 0) fc_adjust_piece_support(fc, pid, +1);

    fc->need_type[cell_frame_degree(r, c)]++;
    for (int dir = 0; dir < 4; dir++) {
        int nr = r + g_dr[dir], nc = c + g_dc[dir];
        if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE) {
            fc->required_color[0]++;
        } else {
            const Oriented *nb = &b->cell[nr][nc];
            if (nb->piece_id != EMPTY_PIECE)
                fc->required_color[nb_edge_toward(nb, dir)]++;
        }
    }

    fc_compute_cell(b, fc, r, c);       /* (r,c) is empty again */
    fc_refresh_neighbors(b, fc, r, c);
    fc_verify_state(b, fc, "dfs_unplace");
}

/* Number of exact fits (0-break placements of unused pieces) at empty (r,c). */
static inline int fc_exact_count(const FcState *fc, int r, int c) {
    /* Off the frontier dom_count is not maintained: the domain is every unused
     * piece of the cell's type, which base_avail counts exactly. */
    return fc_fr_in(fc, r * PUZZLE_SIDE + c) ? (int)fc->dom_count[r][c]
                                          : (int)fc->base_avail[cell_class(r, c)];
}

static inline bool fc_dom_nonzero(const FcState *fc, int r, int c) {
    return fc_exact_count(fc, r, c) != 0;
}


/* -- Hall / deficiency prune ----------------------------------------------- */
/*
 * Bipartite lower bound on the broken edges any completion must still add.
 *
 * Left vertices: the empty cells.  Right vertices: the unused pieces.  Edge
 * (cell, piece) iff SOME rotation of the piece satisfies the frame rule and
 * every color already fixed around the cell - i.e. the piece appears in the
 * cell's exact-fit FC domain.  By Koenig/Ore, a maximum matching leaves exactly
 * d = max over cell subsets S of (|S| - |N(S)|) cells unmatched (the graph's
 * deficiency).  Any completion assigns distinct pieces to cells, so at least d
 * cells receive a NON-adjacent piece; a frame-legal placement of a non-adjacent
 * piece mismatches at least one edge against a neighbour that was already fixed
 * when the domain was computed, and those violated edges are pairwise distinct
 * (each touches exactly one empty cell).  Hence
 *
 *     additional broken edges >= deficiency d,
 *
 * valid at ANY break budget - unlike the per-color marginal count in
 * remaining_feasibility_ex, which treats the four faces of one piece as
 * independently available and therefore misses cross-color contention (one
 * bi-colored piece "promised" to two cells at once).
 *
 * Implementation: greedy pre-match (cells in ascending domain size), then
 * Kuhn augmenting paths for the leftovers, with piece-bitset adjacency.  Early
 * exit as soon as the unmatched count exceeds the budget.  Typical cost is a
 * few thousand word ops per call because the greedy pass matches almost every
 * cell whenever domains are wide.
 */

#define PMASK_WORDS USED_WORDS   /* 256 pieces -> 4 x u64 */

/* Compact every 4th bit (positions 0,4,...,60) into the low 16 bits. */
static inline uint64_t nibble_flags_to_16(uint64_t x) {
    x &= 0x1111111111111111ULL;
    x = (x | (x >> 3))  & 0x0303030303030303ULL;
    x = (x | (x >> 6))  & 0x000F000F000F000FULL;
    x = (x | (x >> 12)) & 0x000000FF000000FFULL;
    x = (x | (x >> 24)) & 0x000000000000FFFFULL;
    return x;
}

/* Collapse an orientation domain (1024 bits) to a piece mask (256 bits). */
static inline void collapse_to_pieces(const OMask *nbm, const OMask *unused4,
                                      uint64_t out[PMASK_WORDS]) {
    for (int pw = 0; pw < PMASK_WORDS; pw++) {
        uint64_t r = 0;
        for (int k = 0; k < 4; k++) {
            uint64_t w = nbm->w[pw*4 + k] & unused4->w[pw*4 + k];
            w |= w >> 1;
            w |= w >> 2;                       /* any bit in nibble -> bit 4i */
            r |= nibble_flags_to_16(w) << (16 * k);
        }
        out[pw] = r;
    }
}

static bool hall_augment(int ci,
                         uint64_t adj[][PMASK_WORDS],
                         int16_t match_cell[NUM_PIECES],
                         uint64_t visited[PMASK_WORDS]) {
    for (int w = 0; w < PMASK_WORDS; w++) {
        uint64_t cand = adj[ci][w] & ~visited[w];
        while (cand) {
            int bit = __builtin_ctzll(cand);
            cand &= cand - 1;
            visited[w] |= 1ULL << bit;
            int p = w * 64 + bit;
            if (match_cell[p] < 0 ||
                hall_augment(match_cell[p], adj, match_cell, visited)) {
                match_cell[p] = (int16_t)ci;
                return true;
            }
        }
    }
    return false;
}

/*
 * Returns true when the deficiency of (cells x unused pieces) provably exceeds
 * `budget` (prune the node).  With out_deficiency non-NULL the full matching is
 * computed and the exact deficiency reported (used at the record root).
 */
static bool hall_prune(const FcState *fc, const Cell *cells, int n_cells,
                       int budget, int *out_deficiency) {
    if (out_deficiency) *out_deficiency = 0;
    if (n_cells <= 0) return false;
    if (n_cells > MAX_SEQ_LEN) fatal("hall_prune: %d cells", n_cells);

    static _Thread_local uint64_t adj[MAX_SEQ_LEN][PMASK_WORDS];
    int cnt[MAX_SEQ_LEN];
    for (int i = 0; i < n_cells; i++) {
        collapse_to_pieces(&fc->nbmask[cells[i].row][cells[i].col],
                           &fc->unused4, adj[i]);
        int n = 0;
        for (int w = 0; w < PMASK_WORDS; w++) n += __builtin_popcountll(adj[i][w]);
        cnt[i] = n;
    }

    /* Cells in ascending domain size (counting sort; domains are <= 256). */
    int order[MAX_SEQ_LEN];
    {
        int bucket[NUM_PIECES + 1] = {0};
        for (int i = 0; i < n_cells; i++) bucket[cnt[i]]++;
        int acc = 0;
        for (int k = 0; k <= NUM_PIECES; k++) { int t = bucket[k]; bucket[k] = acc; acc += t; }
        for (int i = 0; i < n_cells; i++) order[bucket[cnt[i]]++] = i;
    }

    int16_t match_cell[NUM_PIECES];
    memset(match_cell, -1, sizeof(match_cell));
    uint64_t piece_taken[PMASK_WORDS] = {0};

    int deferred[MAX_SEQ_LEN];
    int n_deferred = 0;
    int unmatched = 0;

    /* Greedy pass: first free piece in the cell's domain. */
    for (int oi = 0; oi < n_cells; oi++) {
        int ci = order[oi];
        if (cnt[ci] == 0) {                    /* empty domain: never matchable */
            if (++unmatched > budget) return true;
            continue;
        }
        bool got = false;
        for (int w = 0; w < PMASK_WORDS && !got; w++) {
            uint64_t freep = adj[ci][w] & ~piece_taken[w];
            if (freep) {
                int bit = __builtin_ctzll(freep);
                piece_taken[w] |= 1ULL << bit;
                match_cell[w * 64 + bit] = (int16_t)ci;
                got = true;
            }
        }
        if (!got) deferred[n_deferred++] = ci;
    }

    /* Augmenting paths for the leftovers. */
    for (int di = 0; di < n_deferred; di++) {
        uint64_t visited[PMASK_WORDS] = {0};
        if (!hall_augment(deferred[di], adj, match_cell, visited)) {
            if (++unmatched > budget) return true;
        }
    }

    if (out_deficiency) *out_deficiency = unmatched;
    return unmatched > budget;
}

/*
 * Count broken internal edges on a COMPLETE board and how many distinct pieces
 * are incident to at least one broken edge (clustering metric).  Each internal
 * edge is counted once (right edge of (r,c) vs left of (r,c+1); top of (r,c) vs
 * bottom of (r+1,c)).  Border edges are not internal and are ignored here.
 */
static void board_break_stats(const Board *b, int *out_breaks, int *out_pieces) {
    int breaks = 0;
    bool touched[NUM_PIECES];
    memset(touched, 0, sizeof(touched));
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) continue;
            if (c+1 < PUZZLE_SIDE) {
                const Oriented *e = &b->cell[r][c+1];
                if (e->piece_id != EMPTY_PIECE && o->right != e->left) {
                    breaks++;
                    touched[o->piece_id] = true;
                    touched[e->piece_id] = true;
                }
            }
            if (r+1 < PUZZLE_SIDE) {
                const Oriented *n = &b->cell[r+1][c];
                if (n->piece_id != EMPTY_PIECE && o->top != n->bottom) {
                    breaks++;
                    touched[o->piece_id] = true;
                    touched[n->piece_id] = true;
                }
            }
        }
    }
    int npieces = 0;
    for (int i = 0; i < NUM_PIECES; i++) if (touched[i]) npieces++;
    if (out_breaks) *out_breaks = breaks;
    if (out_pieces) *out_pieces = npieces;
}

/*
 * Count matched (connected) and broken internal edges on any board (partial or
 * complete).  Each internal adjacency between two placed pieces is one edge:
 * matched if the touching colours are equal, broken otherwise.  Empty cells
 * contribute nothing.  Border (gray-0) edges are not internal and are ignored.
 */
static void board_edge_counts(const Board *b, int *out_connected, int *out_broken) {
    int conn = 0, brk = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) continue;
            if (c+1 < PUZZLE_SIDE) {
                const Oriented *e = &b->cell[r][c+1];
                if (e->piece_id != EMPTY_PIECE) { if (o->right == e->left) conn++; else brk++; }
            }
            if (r+1 < PUZZLE_SIDE) {
                const Oriented *n = &b->cell[r+1][c];
                if (n->piece_id != EMPTY_PIECE) { if (o->top == n->bottom) conn++; else brk++; }
            }
        }
    }
    if (out_connected) *out_connected = conn;
    if (out_broken)    *out_broken    = brk;
}

/* Count occupied cells on the four exterior sides.  Corners count once in
 * border_total and once in each incident side count.  This diagnostic is
 * especially useful for 2sides/4sides, whose purpose is visible side growth. */
static void board_border_counts(const Board *b,
                                int *border_total,
                                int *left, int *right,
                                int *bottom, int *top) {
    int nb = 0, nl = 0, nr = 0, nd = 0, nu = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (b->cell[r][c].piece_id == EMPTY_PIECE) continue;
            bool on_left   = (c == 0);
            bool on_right  = (c == PUZZLE_SIDE - 1);
            bool on_bottom = (r == 0);
            bool on_top    = (r == PUZZLE_SIDE - 1);
            if (on_left)   nl++;
            if (on_right)  nr++;
            if (on_bottom) nd++;
            if (on_top)    nu++;
            if (on_left || on_right || on_bottom || on_top) nb++;
        }
    }
    if (border_total) *border_total = nb;
    if (left)         *left         = nl;
    if (right)        *right        = nr;
    if (bottom)       *bottom       = nd;
    if (top)          *top          = nu;
}

/*
 * Validate a partial board.  `max_breaks` internal adjacency mismatches are
 * tolerated (for mismatch mode and for re-reading this program's own break-
 * carrying best-partial output); the gray-0 frame rule and the placed-count are
 * always strict.
 */
static bool validate_partial_board_ex(const Board *b, int n_placed, int max_breaks,
                                      char *why, size_t why_sz) {
    int placed = 0;
    int breaks = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) continue;
            placed++;
            if (!frame_zero_rule_ok(r, c, o)) {
                snprintf(why, why_sz,
                         "frame-zero violation at (r=%d,c=%d) piece=%d rot=%u",
                         r, c, (int)o->piece_id, (unsigned)o->rotation);
                return false;
            }
            if (c+1 < PUZZLE_SIDE && b->cell[r][c+1].piece_id != EMPTY_PIECE &&
                o->right != b->cell[r][c+1].left) {
                if (++breaks > max_breaks) {
                    snprintf(why, why_sz, "horizontal mismatch at (r=%d,c=%d)", r, c);
                    return false;
                }
            }
            if (r+1 < PUZZLE_SIDE && b->cell[r+1][c].piece_id != EMPTY_PIECE &&
                o->top != b->cell[r+1][c].bottom) {
                if (++breaks > max_breaks) {
                    snprintf(why, why_sz, "vertical mismatch at (r=%d,c=%d)", r, c);
                    return false;
                }
            }
        }
    }
    if (placed != n_placed) {
        snprintf(why, why_sz, "count mismatch: placed=%d expected=%d", placed, n_placed);
        return false;
    }
    return true;
}

/*
 * Lenient full-board check for mismatch mode: every cell must be filled and
 * obey the gray-0 frame rule, but up to `max_breaks` broken internal edges are
 * tolerated.  The actual broken-edge count is returned via *out_breaks.  Fails
 * only on a structural defect (empty cell, frame violation) or if breaks exceed
 * max_breaks (an internal-consistency guard - should never happen).
 */
static bool validate_complete_board_lenient(const Board *b, int max_breaks,
                                            int *out_breaks, int *out_pieces,
                                            char *why, size_t why_sz) {
    int placed = board_count_placed(b);
    if (placed != NUM_PIECES) {
        snprintf(why, why_sz, "full board has %d pieces, expected %d", placed, NUM_PIECES);
        return false;
    }
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) {
                snprintf(why, why_sz, "empty cell at (r=%d,c=%d)", r, c); return false;
            }
            if (!frame_zero_rule_ok(r, c, o)) {
                snprintf(why, why_sz, "frame-zero violation at (r=%d,c=%d)", r, c); return false;
            }
        }
    }
    int breaks = 0, pieces = 0;
    board_break_stats(b, &breaks, &pieces);
    if (out_breaks) *out_breaks = breaks;
    if (out_pieces) *out_pieces = pieces;
    if (breaks > max_breaks) {
        snprintf(why, why_sz, "broken edges %d exceed allowed %d", breaks, max_breaks);
        return false;
    }
    return true;
}

/* -- Search sequence ---------------------------------------------------------- */

/*
 * spiralout -- inside-out rectilinear ring path.  Unlike centerout (sorted
 * by distance, ragged frontier) this walks contiguous rings with fixed
 * chirality, so every new cell touches the previous ring and the previous cell
 * (typically 2 fixed sides).  Ring k (k=7 innermost 2x2 .. 0 border) is walked
 *   left column (top-1 down to bottom), bottom row (left+1 .. right),
 *   right column (bottom+1 .. top), top row (right-1 down to left),
 * so ring k ends at its own top-left corner, adjacent to ring k-1's entry.
 * First cell placed is (7,7); the final border ring passes the lower-left
 * corner (0,0), the lower-right (0,15), the upper-right (15,15), and ends at
 * the TOP-LEFT corner (r=15,c=0) -- the last piece placed.
 */
static int g_spiralout_key[PUZZLE_SIDE][PUZZLE_SIDE];

static void build_spiralout_table(void) {
    int idx = 0;
    bool seen[PUZZLE_SIDE][PUZZLE_SIDE];
    memset(seen, 0, sizeof(seen));
    for (int k = PUZZLE_SIDE/2 - 1; k >= 0; k--) {
        int lo = k, hi = PUZZLE_SIDE - 1 - k;
        for (int r = hi-1; r >= lo; r--) { g_spiralout_key[r][lo] = idx++; seen[r][lo] = true; }
        for (int c = lo+1; c <= hi; c++) { g_spiralout_key[lo][c] = idx++; seen[lo][c] = true; }
        for (int r = lo+1; r <= hi; r++) { g_spiralout_key[r][hi] = idx++; seen[r][hi] = true; }
        for (int c = hi-1; c >= lo; c--) { g_spiralout_key[hi][c] = idx++; seen[hi][c] = true; }
    }
    if (idx != NUM_PIECES)
        fatal("spiralout table covers %d cells, expected %d", idx, NUM_PIECES);
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            if (!seen[r][c]) fatal("spiralout table misses cell (r=%d,c=%d)", r, c);
    if (g_spiralout_key[PUZZLE_SIDE-1][0] != NUM_PIECES - 1)
        fatal("spiralout table does not end at the top-left corner");
}

/*
 * Static-order sort key for an empty cell (r,c).  Lower key is filled first.
 * For ORD_MRV the static key is irrelevant (cells are chosen dynamically); we
 * fall back to row-major so the initial array is deterministic.
 *
 * Rows are indexed with r=0 at the bottom, so "rowmajor" fills bottom-to-top.
 */
static long order_key(OrderMode m, int r, int c) {
    const int S = PUZZLE_SIDE, N = PUZZLE_SIDE - 1;
    /* --reverse gives each order its natural opposite direction.  Linear orders
     * mirror their scan; ring/distance orders keep their shell bucket (so
     * "border-first" stays border-first) and TRANSPOSE the within-shell walk,
     * which flips the traversal chirality.  MRV is unaffected: its key is only a
     * deterministic fallback, so --reverse is deliberately ignored there. */
    switch (m) {
        case ORD_COLMAJOR:
            /* fwd: columns L->R, each col bottom->top.
             * rev: columns R->L, each col top->bottom (180 deg). */
            return g_reverse ? (long)(N - c) * S + (N - r)
                             : (long)c * S + r;
        case ORD_SNAKE: {
            /* rev flips each row's scan direction (rows stay bottom->top). */
            int cc = g_reverse ? ((r & 1) ? c : (N - c))
                               : ((r & 1) ? (N - c) : c);
            return (long)r * S + cc;
        }
        case ORD_SPIRAL: {
            /* outside-in: smaller ring (closer to border) first.
             * rev transposes the within-ring walk -> up the left column first. */
            int ring = r; int t;
            t = N - r; if (t < ring) ring = t;
            t = c;     if (t < ring) ring = t;
            t = N - c; if (t < ring) ring = t;
            long sec = g_reverse ? (long)c * S + r : (long)r * S + c;
            return (long)ring * (S * S) + sec;
        }
        case ORD_CENTEROUT: {
            /* inside-out: smaller squared distance to centre (7.5,7.5) first.
             * Use doubled coords to keep integers: (2r-15)^2 + (2c-15)^2.
             * rev transposes the within-shell walk (chirality flip). */
            int dr = 2*r - N;
            int dc = 2*c - N;
            long sec = g_reverse ? (long)c * S + r : (long)r * S + c;
            return (long)(dr*dr + dc*dc) * (S * S) + sec;
        }
        case ORD_SPIRALOUT:
            /* inside-out ring path; rings are symmetric under transpose, so
             * looking up the transposed cell flips chirality while keeping the
             * inside-out progression. */
            return g_reverse ? (long)g_spiralout_key[c][r]
                             : (long)g_spiralout_key[r][c];
        case ORD_ROWMAJOR:
            /* rev: each row R->L, rows stay bottom->top. */
            return g_reverse ? (long)r * S + (N - c)
                             : (long)r * S + c;
        case ORD_MRV:
        default:
            return (long)r * S + c;
    }
}

typedef struct { long key; Cell cell; } OrderItem;

static int order_item_cmp(const void *pa, const void *pb) {
    const OrderItem *a = pa, *b = pb;
    if (a->key < b->key) return -1;
    if (a->key > b->key) return 1;
    return 0;
}

static void side_sequence_add(const Board *b,
                              bool seen[PUZZLE_SIDE][PUZZLE_SIDE],
                              Cell *seq, int *n, int r, int c) {
    if (r < 0 || r >= PUZZLE_SIDE || c < 0 || c >= PUZZLE_SIDE) return;
    if (seen[r][c] || b->cell[r][c].piece_id != EMPTY_PIECE) return;
    if (!cell_in_band_search(r, c)) return;
    if (*n >= MAX_SEQ_LEN)
        fatal("search sequence overflow (MAX_SEQ_LEN=%d)", MAX_SEQ_LEN);
    seen[r][c] = true;
    seq[(*n)++] = (Cell){(int8_t)r, (int8_t)c};
}

/* Literal side-growth orders.  There is no MRV and no candidate-count tie
 * break here.
 *
 * 2sides, for every horizontal inset d:
 *   row 0 left, row 0 right, row 1 left, row 1 right, ...
 * This gives every row one cell from each lateral side before moving the two
 * fronts one column toward the centre.
 *
 * 4sides uses concentric insets and cycles left, right, bottom, top for each
 * coordinate along the current ring.  Duplicate corner visits are suppressed.
 * Thus every row receives its lateral cells and every column receives its
 * bottom/top cells before the search moves to the next inner ring.
 *
 * --frame_last moves the open frame cells to the end, in the order the sweep
 * visits them, after every inner cell. */
static void build_side_sequence(const Board *b, Cell *seq, int *n_seq,
                                OrderMode mode) {
    bool seen[PUZZLE_SIDE][PUZZLE_SIDE];
    memset(seen, 0, sizeof(seen));
    int n = 0;

    if (mode == ORD_2SIDES) {
        for (int d = 0; d < (PUZZLE_SIDE + 1) / 2; d++) {
            int left = d;
            int right = PUZZLE_SIDE - 1 - d;
            for (int r = 0; r < PUZZLE_SIDE; r++) {
                side_sequence_add(b, seen, seq, &n, r, left);
                side_sequence_add(b, seen, seq, &n, r, right);
            }
        }
    } else {
        for (int d = 0; d < (PUZZLE_SIDE + 1) / 2; d++) {
            int lo = d;
            int hi = PUZZLE_SIDE - 1 - d;
            for (int i = lo; i <= hi; i++) {
                side_sequence_add(b, seen, seq, &n, i,  lo); /* left   */
                side_sequence_add(b, seen, seq, &n, i,  hi); /* right  */
                side_sequence_add(b, seen, seq, &n, lo, i ); /* bottom */
                side_sequence_add(b, seen, seq, &n, hi, i ); /* top    */
            }
        }
    }

    if (g_frame_last) {
        Cell frame[MAX_SEQ_LEN];
        int ni = 0, nf = 0;
        for (int i = 0; i < n; i++) {
            if (is_frame_cell(seq[i].row, seq[i].col)) frame[nf++] = seq[i];
            else                                       seq[ni++] = seq[i];
        }
        memcpy(seq + ni, frame, (size_t)nf * sizeof(Cell));
    }

    int expected = board_count_searchable(b);
    if (n != expected)
        fatal("%s sequence covers %d empty cells, expected %d",
              order_name(mode), n, expected);
    *n_seq = n;
}

/* Build the list of empty cells ordered by the given static pattern. */
static void build_search_sequence_ordered(const Board *b, Cell *seq, int *n_seq,
                                          OrderMode mode) {
    if (order_is_side_growth(mode)) {
        build_side_sequence(b, seq, n_seq, mode);
        return;
    }

    OrderItem items[MAX_SEQ_LEN];
    int n = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            if (b->cell[r][c].piece_id == EMPTY_PIECE && cell_in_band_search(r, c)) {
                if (n >= MAX_SEQ_LEN)
                    fatal("search sequence overflow (MAX_SEQ_LEN=%d)", MAX_SEQ_LEN);
                /* --frame_last: past every key order_key() gives (< 2^20) */
                items[n].key  = order_key(mode, r, c) +
                                (g_frame_last && is_frame_cell(r, c) ? (1L << 40) : 0);
                items[n].cell = (Cell){(int8_t)r, (int8_t)c};
                n++;
            }
    qsort(items, (size_t)n, sizeof(OrderItem), order_item_cmp);
    for (int i = 0; i < n; i++) seq[i] = items[i].cell;
    *n_seq = n;
}

/* A short runtime trace makes stale binaries and accidental MRV routing
 * immediately obvious.  For 2sides the first layer must be the two lateral
 * border cells of each row; for 4sides it must be the outer L/R/B/T ring
 * (under --frame_last: the first inner layer, the frame coming last). */
static void print_side_sequence_preview(const Cell *seq, int n_seq) {
    int show = n_seq < 32 ? n_seq : 32;
    printf("[side-order] exact deferred-growth sequence; first %d/%d empty targets:",
           show, n_seq);
    for (int i = 0; i < show; i++)
        printf(" (%d,%d)", (int)seq[i].row, (int)seq[i].col);
    if (show < n_seq) printf(" ...");
    printf("\n");
}


/* -- Remaining-subproblem feasibility ----------------------------------------- */

typedef enum {
    FEAS_OK=0,
    FEAS_TYPE_MISMATCH,
    FEAS_COLOR_DEFICIT,
    FEAS_COLOR_ODD,
    FEAS_EMPTY_DOMAIN,
    FEAS_EDGE_SUPPLY
} FeasCode;

typedef struct {
    FeasCode code;
    int color;
    int available, required, remainder;
    int need_type[3], avail_type[3];
} FeasIssue;

static const char *feas_code_name(FeasCode c) {
    switch (c) {
        case FEAS_OK:            return "ok";
        case FEAS_TYPE_MISMATCH: return "type_mismatch";
        case FEAS_COLOR_DEFICIT: return "color_deficit";
        case FEAS_COLOR_ODD:     return "color_odd_surplus";
        case FEAS_EMPTY_DOMAIN:  return "empty_exact_domain";
        case FEAS_EDGE_SUPPLY:   return "edge_supply";
        default:                 return "unknown";
    }
}

static void describe_feas(const FeasIssue *x, char *buf, size_t cap) {
    if (!x || x->code == FEAS_OK) { snprintf(buf, cap, "ok"); return; }
    if (x->code == FEAS_TYPE_MISMATCH) {
        snprintf(buf, cap, "type_mismatch need(inner/edge/corner)=%d/%d/%d avail=%d/%d/%d",
                 x->need_type[0], x->need_type[1], x->need_type[2],
                 x->avail_type[0], x->avail_type[1], x->avail_type[2]);
        return;
    }
    if (x->code == FEAS_EMPTY_DOMAIN) {
        snprintf(buf, cap, "empty_exact_domain cells=%d remaining_break_budget=%d",
                 x->required, x->available);
        return;
    }
    if (x->code == FEAS_EDGE_SUPPLY) {
        snprintf(buf, cap, "edge_supply deficit=%d remaining_break_budget=%d",
                 x->required, x->available);
        return;
    }
    snprintf(buf, cap, "%s color=%d available=%d required=%d surplus=%d",
             feas_code_name(x->code), x->color, x->available, x->required, x->remainder);
}

/*
 * --edge_supply.  An open frame cell other than a corner whose inward neighbour
 * is placed takes an edge piece, and its inward edge matches only if that
 * piece's inner face (g_edge_inner) has the neighbour's colour.  Each unused
 * edge piece serves one cell, so at least sum over colours x of
 * max(0, cells demanding x - unused edge pieces with inner face x) of these
 * edges break.  It is Hall's bound on just these cells, cheap enough for every
 * placement; it changes only when a frame or ring-1 cell is placed.
 */
static inline bool near_frame_cell(int r, int c) {
    return r <= 1 || c <= 1 || r >= PUZZLE_SIDE - 2 || c >= PUZZLE_SIDE - 2;
}

static int edge_supply_deficit(const Board *b) {
    int need[NUM_COLORS] = {0}, n = 0;
    for (int i = 1; i < PUZZLE_SIDE - 1; i++) {
        const int L = PUZZLE_SIDE - 1;
        /* (cell, its inward neighbour, the neighbour's face toward it) */
        if (b->cell[0][i].piece_id == EMPTY_PIECE && b->cell[1][i].piece_id != EMPTY_PIECE)
            { need[b->cell[1][i].bottom]++; n++; }
        if (b->cell[L][i].piece_id == EMPTY_PIECE && b->cell[L-1][i].piece_id != EMPTY_PIECE)
            { need[b->cell[L-1][i].top]++; n++; }
        if (b->cell[i][0].piece_id == EMPTY_PIECE && b->cell[i][1].piece_id != EMPTY_PIECE)
            { need[b->cell[i][1].left]++; n++; }
        if (b->cell[i][L].piece_id == EMPTY_PIECE && b->cell[i][L-1].piece_id != EMPTY_PIECE)
            { need[b->cell[i][L-1].right]++; n++; }
    }
    if (n == 0) return 0;
    for (int j = 0; j < g_pieces_by_zero_n[1]; j++) {
        int pid = g_pieces_by_zero[1][j];
        if (!used_test(b->used, pid)) need[g_edge_inner[pid]]--;
    }
    int deficit = 0;
    for (int x = 0; x < NUM_COLORS; x++)
        if (need[x] > 0) deficit += need[x];
    return deficit;
}

/*
 * `budget` is the number of broken internal edges still allowed in the
 * remaining subproblem.  The colour accounting adapts to it soundly:
 *
 *   budget == 0  -> every remaining edge must match exactly: a colour needs a
 *                  non-negative, EVEN surplus.
 *   budget  > 0  -> up to `budget` edges may break.  Breaking one edge frees
 *                  exactly one unmet colour demand, so completing the board
 *                  requires AT LEAST (sum of positive colour deficits) broken
 *                  edges.  Hence if deficit_total > budget the node is provably
 *                  infeasible and is pruned.  The evenness test is not sound
 *                  once breaks are permitted, so it is skipped.
 *
 * The type-count prune and the colour-range sanity check are always applied
 * (mismatches change neither piece types nor the gray-0 frame structure).
 */
static bool remaining_feasibility_ex(const Board *b, const FcState *fc,
                                     FeasIssue *issue, int budget) {
    const int16_t *required  = fc->required_color;
    const int16_t *need_type = fc->need_type;
    const int16_t *available = b->avail_color;
    const int16_t *avail_type= b->avail_type;

    if (issue) { memset(issue, 0, sizeof(*issue)); issue->code = FEAS_OK; issue->color = -1; }

#ifdef VERIFY_AVAIL
    {
        int chk_c[NUM_COLORS] = {0}, chk_t[3] = {0,0,0};
        int chk_req[NUM_COLORS] = {0}, chk_need[3] = {0,0,0};
        for (int pid = 0; pid < NUM_PIECES; pid++) {
            if (used_test(b->used, pid)) continue;
            chk_c[g_seed_top[pid]]++; chk_c[g_seed_right[pid]]++;
            chk_c[g_seed_bottom[pid]]++; chk_c[g_seed_left[pid]]++;
            int z = g_piece_zero_count[pid]; if (z>=0&&z<=2) chk_t[z]++;
        }
        for (int r = 0; r < PUZZLE_SIDE; r++) for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (b->cell[r][c].piece_id != EMPTY_PIECE) continue;
            chk_need[cell_frame_degree(r,c)]++;
            for (int dir = 0; dir < 4; dir++) {
                int nr=r+g_dr[dir], nc=c+g_dc[dir];
                if (nr<0||nr>=PUZZLE_SIDE||nc<0||nc>=PUZZLE_SIDE) chk_req[0]++;
                else if (b->cell[nr][nc].piece_id != EMPTY_PIECE)
                    chk_req[nb_edge_toward(&b->cell[nr][nc],dir)]++;
            }
        }
        for (int k = 0; k < NUM_COLORS; k++) {
            if (chk_c[k] != available[k]) fatal("avail_color[%d] %d != %d", k, available[k], chk_c[k]);
            if (chk_req[k] != required[k]) fatal("required_color[%d] %d != %d", k, required[k], chk_req[k]);
        }
        for (int z = 0; z < 3; z++) {
            if (chk_t[z] != avail_type[z]) fatal("avail_type[%d] %d != %d", z, avail_type[z], chk_t[z]);
            if (chk_need[z] != need_type[z]) fatal("need_type[%d] %d != %d", z, need_type[z], chk_need[z]);
        }
    }
#endif

    for (int z = 0; z <= 2; z++) {
        if (need_type[z] != avail_type[z]) {
            if (issue) {
                issue->code = FEAS_TYPE_MISMATCH; issue->color = z;
                for (int k = 0; k <= 2; k++) {
                    issue->need_type[k] = need_type[k];
                    issue->avail_type[k] = avail_type[k];
                }
            }
            return false;
        }
    }

    if (budget <= 0) {
        for (int col = 0; col < NUM_COLORS; col++) {
            int rem = available[col] - required[col];
            if (rem < 0) {
                if (issue) {
                    issue->code = FEAS_COLOR_DEFICIT; issue->color = col;
                    issue->available = available[col]; issue->required = required[col]; issue->remainder = rem;
                }
                return false;
            }
            if (rem & 1) {
                if (issue) {
                    issue->code = FEAS_COLOR_ODD; issue->color = col;
                    issue->available = available[col]; issue->required = required[col]; issue->remainder = rem;
                }
                return false;
            }
        }
    } else {
        int deficit_total = 0;
        int worst_col = -1, worst_def = 0;
        for (int col = 0; col < NUM_COLORS; col++) {
            int def = required[col] - available[col];
            if (def > 0) {
                deficit_total += def;
                if (def > worst_def) { worst_def = def; worst_col = col; }
            }
        }
        if (deficit_total > budget) {
            if (issue) {
                issue->code = FEAS_COLOR_DEFICIT; issue->color = worst_col;
                issue->available = worst_col >= 0 ? available[worst_col] : 0;
                issue->required  = worst_col >= 0 ? required[worst_col]  : 0;
                issue->remainder = -deficit_total;
            }
            return false;
        }
    }

    if (issue) {
        for (int k = 0; k <= 2; k++) {
            issue->need_type[k] = need_type[k];
            issue->avail_type[k] = avail_type[k];
        }
    }
    return true;
}


/* -- DFS statistics ----------------------------------------------------------- */

typedef struct {
    uint64_t visits[MAX_SEQ_LEN+1];
    uint64_t piece_tests[MAX_SEQ_LEN+1];
    uint64_t type_rejects[MAX_SEQ_LEN+1];
    uint64_t rotation_tests[MAX_SEQ_LEN+1];
    uint64_t fit_ok[MAX_SEQ_LEN+1];
    uint64_t reject_zero[MAX_SEQ_LEN+1];
    uint64_t reject_left[MAX_SEQ_LEN+1];
    uint64_t reject_bottom[MAX_SEQ_LEN+1];
    uint64_t reject_top[MAX_SEQ_LEN+1];
    uint64_t reject_right[MAX_SEQ_LEN+1];
    uint64_t parity_rejects[MAX_SEQ_LEN+1];
    uint64_t fc_rejects[MAX_SEQ_LEN+1];    /* global empty-domain lower bound */
    uint64_t hall_rejects[MAX_SEQ_LEN+1];  /* Hall/deficiency matching prune */
    uint64_t closing_rejects[MAX_SEQ_LEN+1];  /* --closing_cut */
    uint64_t edge_rejects[MAX_SEQ_LEN+1];  /* --edge_supply */
    uint64_t hall_calls[MAX_SEQ_LEN+1];
    uint64_t recursed[MAX_SEQ_LEN+1];
    uint64_t dead_nodes[MAX_SEQ_LEN+1];
    uint64_t completed_leaves;
    int max_depth_entered;       /* deepest recursive node entered */
    int max_placed_attempted;    /* deepest placement, including immediately-pruned children */
    int first_dead_depth_seen;   /* shallowest dead selected cell, deterministic after merge */
    int first_dead_row;
    int first_dead_col;
} DfsStats;

static void stats_init(DfsStats *st) {
    memset(st, 0, sizeof(*st));
    st->first_dead_depth_seen = -1;
    st->first_dead_row = -1;
    st->first_dead_col = -1;
}

static void stats_note_dead(DfsStats *st, int depth, int row, int col) {
    st->dead_nodes[depth]++;
    if (st->first_dead_depth_seen < 0 || depth < st->first_dead_depth_seen ||
        (depth == st->first_dead_depth_seen &&
         (row < st->first_dead_row ||
          (row == st->first_dead_row && col < st->first_dead_col)))) {
        st->first_dead_depth_seen = depth;
        st->first_dead_row = row;
        st->first_dead_col = col;
    }
}

static void stats_merge(DfsStats *dst, const DfsStats *src) {
#define MERGE_FIELD(field) \
    for (int _i = 0; _i <= MAX_SEQ_LEN; _i++) dst->field[_i] += src->field[_i]
    MERGE_FIELD(visits);
    MERGE_FIELD(piece_tests);
    MERGE_FIELD(type_rejects);
    MERGE_FIELD(rotation_tests);
    MERGE_FIELD(fit_ok);
    MERGE_FIELD(reject_zero);
    MERGE_FIELD(reject_left);
    MERGE_FIELD(reject_bottom);
    MERGE_FIELD(reject_top);
    MERGE_FIELD(reject_right);
    MERGE_FIELD(parity_rejects);
    MERGE_FIELD(fc_rejects);
    MERGE_FIELD(hall_rejects);
    MERGE_FIELD(closing_rejects);
    MERGE_FIELD(edge_rejects);
    MERGE_FIELD(hall_calls);
    MERGE_FIELD(recursed);
    MERGE_FIELD(dead_nodes);
#undef MERGE_FIELD
    dst->completed_leaves += src->completed_leaves;
    if (src->max_depth_entered > dst->max_depth_entered)
        dst->max_depth_entered = src->max_depth_entered;
    if (src->max_placed_attempted > dst->max_placed_attempted)
        dst->max_placed_attempted = src->max_placed_attempted;
    if (src->first_dead_depth_seen >= 0 &&
        (dst->first_dead_depth_seen < 0 ||
         src->first_dead_depth_seen < dst->first_dead_depth_seen ||
         (src->first_dead_depth_seen == dst->first_dead_depth_seen &&
          (src->first_dead_row < dst->first_dead_row ||
           (src->first_dead_row == dst->first_dead_row &&
            src->first_dead_col < dst->first_dead_col))))) {
        dst->first_dead_depth_seen = src->first_dead_depth_seen;
        dst->first_dead_row = src->first_dead_row;
        dst->first_dead_col = src->first_dead_col;
    }
}

static uint64_t sum_array(const uint64_t a[], int n) {
    uint64_t s = 0;
    int lim = n < MAX_SEQ_LEN ? n : MAX_SEQ_LEN;
    for (int i = 0; i <= lim; i++) s += a[i];
    return s;
}

#define TOTAL(field, st, ns)  sum_array((st)->field, (ns))

static int first_dead_depth(const DfsStats *st, int n_seq) {
    (void)n_seq;
    return st->first_dead_depth_seen;
}

/* -- Solution output ---------------------------------------------------------- */

static void board_to_pos_rot(const Board *b, int pos[NUM_PIECES], int rot[NUM_PIECES]) {
    for (int i = 0; i < NUM_PIECES; i++) { pos[i] = CSV_UNPLACED; rot[i] = 0; }
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) continue;
            int pid = (int)o->piece_id;
            pos[pid] = r * PUZZLE_SIDE + c;
            rot[pid] = (int)o->rotation;
        }
    }
}

static void write_band_partial(const Board *b,
                               const char *config_id_str, long long row);

/*
 * Write a full solution. Board b is in rotated frame.
 * ASCII display uses rotated frame; CSV/txt output uses original frame.
 *
 * With a stop band the board is deliberately incomplete, so the full-board
 * validator below -- which treats any empty cell as a defect -- cannot run and
 * the band writer takes over.  Routing both through here means the four DFS
 * leaves need no knowledge of which mode they are in.
 */
static uint64_t write_solution(const Board *b,
                                const char *config_id_str, long long row) {
    char why[256];
    if (g_stop_active) {
        write_band_partial(b, config_id_str, row);
        uint64_t n;
        #pragma omp atomic capture
        n = ++g_total_solutions;
        return n;
    }
    /* For validation: use original frame */
    Board orig;
    const Board *out_b;
    if (g_rotation > 0) {
        inverse_rotation_k(&orig, b, g_rotation);
        out_b = &orig;
    } else {
        out_b = b;
    }

    /* A released board stops short of the end on purpose, so the full-board
     * validator below cannot run.  It is an exact search (--early_release
     * requires --breaks 0), so a broken edge or a frame violation here is an
     * internal error, never a result. */
    if (release_on()) {
        int placed = board_count_placed(out_b);
        if (!validate_partial_board_ex(out_b, placed, 0, why, sizeof(why)))
            fatal("internal error: invalid released board from row %lld: %s",
                  row, why);
        uint64_t n;
        #pragma omp atomic capture
        n = ++g_total_solutions;
        if (g_verbose) {
            int conn = 0, brk = 0;
            board_edge_counts(out_b, &conn, &brk);
            #pragma omp critical(stdout_print)
            {
                char tg[CONFIG_ID_LEN + 48];
                printf("*** RELEASED %" PRIu64 " [%s]  t=%.3fs"
                       "  placed=%d/%d  connected_edges=%d ***\n",
                       n, row_tag(tg, sizeof(tg), row, config_id_str), elapsed_wall(),
                       placed, NUM_PIECES, conn);
                fflush(stdout);
            }
        }
        return n;
    }

    int sol_breaks = 0, sol_break_pieces = 0;
    /* Tolerate up to the theoretical maximum of internal breaks: the board may
     * legitimately carry breaks (from a break-carrying input and/or the budget).
     * Structural defects (empty cell, frame rule) still abort. */
    if (!validate_complete_board_lenient(out_b, 2*PUZZLE_SIDE*(PUZZLE_SIDE-1),
                                         &sol_breaks, &sol_break_pieces,
                                         why, sizeof(why)))
        fatal("internal error: invalid full solution from row %lld: %s", row, why);
    int sol_connected = 2*PUZZLE_SIDE*(PUZZLE_SIDE-1) - sol_breaks;

    uint64_t solnum;
    #pragma omp atomic capture
    solnum = ++g_total_solutions;

    /* The completed board is not written here: each record's best board (a
     * completion when one is found) is streamed once to output.csv at
     * end-of-record.  This only validates, counts, and -- under --verbose --
     * announces the completion. */
    if (g_verbose) {
        #pragma omp critical(stdout_print)
        {
            char tg[CONFIG_ID_LEN + 48];
            printf("*** SOLUTION %" PRIu64 " [%s]  t=%.3fs"
                   "  connected_edges=%d  broken_edges=%d  pieces_with_breaks=%d ***\n",
                   solnum, row_tag(tg, sizeof(tg), row, config_id_str), elapsed_wall(),
                   sol_connected, sol_breaks, sol_break_pieces);
            fflush(stdout);
        }
    }

    return solnum;
}

/* Scores of the rows written to output.csv, for the end-of-run summary
 * (min/max/mean/std/median).  A score is 0..480, so a histogram holds them
 * all; updated under critical(stream_csv) with the row itself. */
#define MAX_SCORE (2 * PUZZLE_SIDE * (PUZZLE_SIDE - 1))
static uint64_t g_score_hist[MAX_SCORE + 1];

/* Append one row to output.csv: id, field2[, identifier], pos[256], rot[256],
 * the arrays in the CSV frame.  `score` is the board's matched-edge count,
 * which is what the summary counts.  Thread-safe. */
static void emit_output_row(const char *id, long long field2, const char *ident,
                            const int pos[NUM_PIECES], const int rot[NUM_PIECES],
                            int score) {
    if (!g_stream_csv) return;
    char buf[CSV_BUF_BYTES]; size_t off = 0;
    appendf(buf, sizeof(buf), &off, "%s,%lld", id, field2);
    if (ident) appendf(buf, sizeof(buf), &off, ",%s", ident);
    for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", pos[i]);
    for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", rot[i]);
    appendf(buf, sizeof(buf), &off, "\n");
    #pragma omp critical(stream_csv)
    { checked_fwrite(buf, 1, off, g_stream_csv, "output.csv");
      checked_fflush(g_stream_csv, "output.csv");
      if (score >= 0 && score <= MAX_SCORE) g_score_hist[score]++; }
}

/* A search-frame board as CSV-frame pos[]/rot[], with its matched-edge count. */
static int board_to_csv_arrays(const Board *b, int pos[NUM_PIECES], int rot[NUM_PIECES]) {
    Board orig;
    const Board *out_b = b;
    if (g_rotation > 0) { inverse_rotation_k(&orig, b, g_rotation); out_b = &orig; }
    int conn = 0, brk = 0;
    board_edge_counts(out_b, &conn, &brk);
    board_to_pos_rot(out_b, pos, rot);
    return conn;
}

/*
 * Stream the single best board for a processed record to output.csv.  Layout
 * is the canonical E555 board row config_id,score,pos[256],rot[256]
 * (514 fields; score = matched internal edges) in the original frame, and the
 * file can be fed straight back in as input.  One line per non-rejected
 * record; thread-safe.  --resume rows go through resume_emit() instead.
 */
static void write_stream_best(const Board *b, const char *config_id_str) {
    if (!g_stream_csv) return;
    int pos[NUM_PIECES], rot_arr[NUM_PIECES];
    int conn = board_to_csv_arrays(b, pos, rot_arr);
    emit_output_row(config_id_str, conn, NULL, pos, rot_arr, conn);
}

/* --resume counters for the end-of-run summary: what came in ... */
static uint64_t g_cnt_resume_fresh     = 0;   /* rows without an identifier, searched */
static uint64_t g_cnt_resume_continued = 0;   /* rows with one, searched on */
static uint64_t g_cnt_resume_below     = 0;   /* skipped by --resume_score, not written */
static uint64_t g_cnt_resume_done_in   = 0;   /* already done: not written again */
static uint64_t g_cnt_resume_mismatch  = 0;   /* identifier does not fit its board */
/* ... and how the searched rows ended. */
static uint64_t g_cnt_end_done    = 0;
static uint64_t g_cnt_end_stopped = 0;
static uint64_t g_cnt_end_after   = 0;

/*
 * Write one --resume row: `out_b` (search frame) is the board, `start_b` (search
 * frame) the start board its identifier describes, and `rc` where the search
 * stopped -- NULL, or a cursor that captured nothing, means the tree is done.
 * keep_id says which: a row read with an identifier, or a fresh one.  Every row
 * keeps the id it was read with.
 */
static void resume_emit(const char *config_id_str, bool keep_id,
                        const Board *out_b, const Board *start_b,
                        const ResumeCursor *rc) {
    int spos[NUM_PIECES], srot[NUM_PIECES];
    board_to_csv_arrays(start_b, spos, srot);
    uint8_t open[NUM_PIECES];
    for (int i = 0; i < NUM_PIECES; i++) open[i] = 1;
    for (int p = 0; p < NUM_PIECES; p++)
        if (spos[p] != CSV_UNPLACED) open[spos[p]] = 0;

    bool done = !rc || !rc->captured || (rc->out_after && rc->n_out == 0);
    char ident[RESUME_ID_MAX];
    resume_format(ident, sizeof(ident), open, resume_start_sum(spos, srot), done,
                  done ? NULL : rc->out, done ? 0 : rc->n_out, !done && rc->out_after, rc);
    uint64_t *cnt = done ? &g_cnt_end_done
                         : (rc->out_after ? &g_cnt_end_after : &g_cnt_end_stopped);
    #pragma omp atomic
    (*cnt)++;
    uint64_t *kind = keep_id ? &g_cnt_resume_continued : &g_cnt_resume_fresh;
    #pragma omp atomic
    (*kind)++;

    int pos[NUM_PIECES], rot_arr[NUM_PIECES];
    int conn = board_to_csv_arrays(out_b, pos, rot_arr);
    emit_output_row(config_id_str, conn, ident, pos, rot_arr, conn);
}

/*
 * write one completed stop band.
 *
 * Same canonical 514-field layout as output.csv, so the finalizer and every
 * other reader take it unchanged; pieces outside the band are simply unplaced,
 * which board_to_pos_rot already renders as CSV_UNPLACED.  Field 2 is the
 * matched-edge count of the band alone -- board_edge_counts skips empty cells,
 * so adjacencies leaving the band are not counted either way.
 *
 * A structural defect (an unfilled band cell, a frame-zero violation) is an
 * internal error and aborts, as in write_solution.  A broken edge only drops
 * the band, counted for the summary: the finalizer would reject it (bands
 * require --breaks 0, so this is a guard).
 */
static void write_band_partial(const Board *b,
                               const char *config_id_str, long long row) {
    if (!g_band_csv) return;
    Board orig;
    const Board *out_b = b;
    if (g_rotation > 0) { inverse_rotation_k(&orig, b, g_rotation); out_b = &orig; }

    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!cell_in_band(r, c)) continue;
            const Oriented *o = &out_b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE)
                fatal("internal error: band cell (r=%d,c=%d) empty at emission "
                      "from row %lld", r, c, row);
            if (!frame_zero_rule_ok(r, c, o))
                fatal("internal error: frame-zero violation at (r=%d,c=%d) in band "
                      "from row %lld", r, c, row);
        }
    }

    int conn = 0, brk = 0;
    board_edge_counts(out_b, &conn, &brk);
    if (brk > 0) {
        #pragma omp atomic update
        g_band_rejected++;
        return;
    }

    int pos[NUM_PIECES], rot_arr[NUM_PIECES];
    board_to_pos_rot(out_b, pos, rot_arr);
    char buf[CSV_BUF_BYTES]; size_t off = 0;
    appendf(buf, sizeof(buf), &off, "%s,%d", config_id_str, conn);
    for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", pos[i]);
    for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", rot_arr[i]);
    appendf(buf, sizeof(buf), &off, "\n");
    /* One fwrite per line keeps the append atomic, so several processes may
     * share one output file the way the beamer's emitters do. */
    #pragma omp critical(band_csv)
    { checked_fwrite(buf, 1, off, g_band_csv, "stop-band csv");
      checked_fflush(g_band_csv, "stop-band csv");
      g_band_emitted++; }
}

/* -- crash-recovery checkpoint + progress heartbeat ------------------------ */

/*
 * Append one re-feedable line (same canonical 514-field layout as output.csv)
 * with a record's CURRENT best board to <output>.checkpoint.csv.  output.csv
 * itself is written only at end-of-record, so without this a killed multi-day
 * run would lose every in-flight record's best.  Bests improve monotonically,
 * so on crash recovery the LAST checkpoint line per record is its best; the
 * file is removed on clean completion (output.csv then holds something at
 * least as good).
 */
static void write_checkpoint_line(const Board *b, const char *config_id_str) {
    if (!g_ckpt_csv) return;
    Board orig;
    const Board *out_b = b;
    if (g_rotation > 0) { inverse_rotation_k(&orig, b, g_rotation); out_b = &orig; }

    int conn = 0, brk = 0;
    board_edge_counts(out_b, &conn, &brk);
    int pos[NUM_PIECES], rot_arr[NUM_PIECES];
    board_to_pos_rot(out_b, pos, rot_arr);
    char buf[CSV_BUF_BYTES]; size_t off = 0;
    appendf(buf, sizeof(buf), &off, "%s,%d", config_id_str, conn);
    for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", pos[i]);
    for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", rot_arr[i]);
    appendf(buf, sizeof(buf), &off, "\n");
    #pragma omp critical(ckpt_csv)
    { checked_fwrite(buf, 1, off, g_ckpt_csv, "checkpoint.csv");
      checked_fflush(g_ckpt_csv, "checkpoint.csv"); }
}

/*
 * Periodic progress line (~every HEARTBEAT_SEC per record) so long searches are
 * observable: current budget level k, lds allowance D, elapsed time, node count
 * and the record's best board so far.  The next-heartbeat slot is claimed with
 * a CAS so exactly one thread prints per interval, even under search-parallel execution.
 * Also flushes a pending ("dirty") checkpoint whose 10 s throttle has expired.
 */
static void heartbeat_maybe(const SearchCtx *cx, double now) {
    /* A ratchet search reports for its record: one line per interval across
     * all of the record's searches, with the record's committed best. */
    SearchLive *hl = cx->rec_live ? cx->rec_live : cx->live;
    RecStat    *rs = cx->rec_live ? cx->rec_rstat : cx->rstat;
    long long now_ms = (long long)((now - g_t_start_wall) * 1000.0);
    long long nxt = atomic_load_explicit(&hl->hb_next_ms, memory_order_relaxed);
    if (now_ms < nxt) return;
    long long claim = now_ms + (long long)(HEARTBEAT_SEC * 1000.0);
    if (!atomic_compare_exchange_strong_explicit(&hl->hb_next_ms, &nxt, claim,
                                                 memory_order_relaxed, memory_order_relaxed))
        return;

    int bt = 0, bc = 0, bb = 0;
    if (rs) {
        omp_set_lock(&g_best_lock);
        bt = atomic_load_explicit(&rs->best_total, memory_order_relaxed);
        bc = rs->best_connected;
        bb = rs->best_broken;
        omp_unset_lock(&g_best_lock);
    }

    unsigned long long nodes =
        atomic_load_explicit(&hl->nodes, memory_order_relaxed);
    char dstr[32] = "";
    if (g_break_mode == BREAK_LDS && cx->k_budget > cx->input_breaks)
        snprintf(dstr, sizeof(dstr), " D=%d", cx->lds_D);
    if (cx->hole > 0)        snprintf(dstr, sizeof(dstr), " hole %d", cx->hole);
    else if (cx->sched)      snprintf(dstr, sizeof(dstr), " schedule restart=%d cap=%d",
                                      cx->step, cx->sched->cap);
    else if (cx->rec_live)   snprintf(dstr, sizeof(dstr), " ratchet step=%d", cx->step);
    #pragma omp critical(stdout_print)
    {
        printf("[%s] progress k=%d%s t=%.0fs nodes=%.1fM "
               "best=%d pieces connected=%d broken=%d\n",
               cx->tag, cx->k_budget, dstr,
               now - cx->record_start, (double)nodes / 1e6, bt, bc, bb);
        fflush(stdout);
    }
}

/*
 * Flush a pending ("dirty") checkpoint whose throttle window has expired.  The
 * Shared checkpoint state is protected by g_best_lock.
 */
static void ckpt_flush_maybe(const SearchCtx *cx, double now) {
    RecStat *rs = cx->rstat;
    if (!g_ckpt_csv || !rs) return;
    bool  do_ckpt = false;
    Board ckpt_copy;
    /* ckpt_dirty and ckpt_next are shared by search workers.  Read them only
     * under the same lock used by try_update_best; the old unlocked fast path
     * was a C data race.  This runs only once per NODE_TICK_BATCH nodes. */
    omp_set_lock(&g_best_lock);
    if (rs->ckpt_dirty && now >= rs->ckpt_next && rs->best_board) {
        ckpt_copy = *rs->best_board;
        rs->ckpt_dirty = false;
        rs->ckpt_next  = now + CKPT_MIN_INTERVAL_SEC;
        do_ckpt = true;
    }
    omp_unset_lock(&g_best_lock);
    if (do_ckpt) write_checkpoint_line(&ckpt_copy, cx->config_id);
}

/* Batched per-node bookkeeping: node counter, deadline check, checkpoint
 * flush, heartbeat. */
#define NODE_TICK_BATCH 4096ULL
static void search_node_tick(const SearchCtx *cx) {
    unsigned long long seen =
        atomic_fetch_add_explicit(&cx->live->nodes, NODE_TICK_BATCH, memory_order_relaxed)
        + NODE_TICK_BATCH;
    if (cx->rec_live)
        atomic_fetch_add_explicit(&cx->rec_live->nodes, NODE_TICK_BATCH, memory_order_relaxed);
    if (g_test_node_budget && seen >= g_test_node_budget) {
        search_request_stop(cx->live, STOP_TIMEOUT);
        return;
    }
    if (g_stop) {
        stop_announce();
        search_request_stop(cx->live, STOP_TIMEOUT);
        return;
    }
    double now = omp_get_wtime();
    if (cx->deadline > 0.0 && now > cx->deadline) {
        search_request_stop(cx->live, STOP_TIMEOUT);
        return;
    }
    ckpt_flush_maybe(cx, now);
    heartbeat_maybe(cx, now);
}

/* -- Per-record status CSV ---------------------------------------------------- */

/*
 * One row is emitted for every parsed record selected for processing.
 */
static void write_status_csv(const char *config_id_str, long long sol_id,
                                    bool valid, const char *status,
                                    int n_placed, int n_empty, int holes_applied,
                                    double elapsed, uint64_t local_solutions,
                                    const FeasIssue *init_issue,
                                    const DfsStats *st, const Cell *seq, int n_seq,
                                    int best_total, int best_connected, int best_broken,
                                    int best_deep_row, int best_deep_col,
                                    int root_deficiency) {
    if (!g_status_csv) return;
    (void)seq;

    int fd = first_dead_depth(st, n_seq);
    int fd_row = st->first_dead_row;
    int fd_col = st->first_dead_col;
    int n_added_best = best_total > n_placed ? best_total - n_placed : 0;

    const char *fcode = (init_issue && init_issue->code != FEAS_OK)
                        ? feas_code_name(init_issue->code) : "ok";

    char buf[CSV_BUF_BYTES]; size_t off = 0;
    appendf(buf, sizeof(buf), &off,
            "%s,%lld,%s,%s,%s,%s,%s,%d,%d,%d,%.6f,%" PRIu64 ","
            "%d,%d,%d,%d,%d,%s,"
            "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
            "%" PRIu64 ",%" PRIu64 ",%d,%d,%d,%d,%d,%d,%d\n",
            config_id_str, sol_id,
            valid ? "yes" : "no",
            status,
            order_name(g_order_mode),
            parallel_mode_name(g_parallel_mode),
            effective_hall_name(),
            n_placed, n_empty, holes_applied,
            elapsed, local_solutions,
            st->max_depth_entered, st->max_placed_attempted,
            fd, fd_row, fd_col,
            fcode,
            TOTAL(visits,        st, n_seq),
            TOTAL(piece_tests,   st, n_seq),
            TOTAL(fit_ok,        st, n_seq),
            TOTAL(parity_rejects,st, n_seq),
            TOTAL(fc_rejects,    st, n_seq),
            TOTAL(hall_calls,    st, n_seq),
            TOTAL(hall_rejects,  st, n_seq),
            best_deep_row, best_deep_col, n_added_best,
            best_total, best_connected, best_broken,
            root_deficiency);

    #pragma omp critical(status_csv_write)
    { checked_fwrite(buf,1,off,g_status_csv,"status.csv");
      checked_fflush(g_status_csv,"status.csv"); }
}

/* -- Best partial board tracking (pure + mismatch tracks, per-record stat) ---- */

/* Strict "a is a better partial than b" ordering: more pieces, then more
 * connected edges, then fewer broken edges, then fewer pieces touched by those
 * breaks.  The final tie-break implements the clustering objective: two breaks
 * on one piece are preferred over two breaks spread across four pieces. */
static bool partial_better(int a_tot, int a_conn, int a_brk, int a_bpieces,
                           int b_tot, int b_conn, int b_brk, int b_bpieces) {
    if (a_tot     != b_tot)     return a_tot     > b_tot;
    if (a_conn    != b_conn)    return a_conn    > b_conn;
    if (a_brk     != b_brk)     return a_brk     < b_brk;
    return a_bpieces < b_bpieces;
}

/*
 * Called after each successful board_place (and at completion).  Routes the
 * board to the PURE track (broken==0) or the MISMATCH track (broken>0), keeping
 * each sorted best-first.  Also updates the per-record running best `rstat`.
 *
 * pure_track_ok is true only at the budget-0 deepening level.  A 0-break board
 * found while a break budget is active is NOT added to the pure track, so the
 * pure result is exactly what a --breaks 0 run produces -- independent of
 * the requested budget.  rstat (the streamed overall best) is always updated.
 */
static void try_update_best(const Board *cur_board,
                            const Board *init_board,
                            int initial_n_placed,
                            int n_total, int n_added,
                            int connected, int breaks,
                            int last_row, int last_col,
                            const char *config_id_str, long long row,
                            RecStat *rstat, bool pure_track_ok) {
    BestPartial *track = NULL; int *count = NULL; atomic_int *floorp = NULL;
    if (breaks > 0) {
        track = g_best_mm; count = &g_best_mm_count; floorp = &g_best_mm_floor;
    } else if (pure_track_ok) {
        track = g_best_pure; count = &g_best_pure_count; floorp = &g_best_pure_floor;
    }

    int rbest = rstat ? atomic_load_explicit(&rstat->best_total, memory_order_relaxed) : INT_MAX;
    int floor_snapshot = floorp ? atomic_load_explicit(floorp, memory_order_relaxed) : INT_MAX;
    bool rstat_cand = (rstat && n_total >= rbest);
    bool track_cand = (g_best_output > 0 && track && n_total >= floor_snapshot);
    if (!rstat_cand && !track_cand) return;

    /* The callers pass every metric; only the break-touched pieces need a scan. */
    int break_pieces = 0;
    if (breaks > 0) board_break_stats(cur_board, NULL, &break_pieces);

    bool  do_ckpt = false;
    Board ckpt_copy;

    omp_set_lock(&g_best_lock);

    if (rstat && partial_better(n_total, connected, breaks, break_pieces,
                                atomic_load_explicit(&rstat->best_total, memory_order_relaxed),
                                rstat->best_connected,
                                rstat->best_broken, rstat->best_break_pieces)) {
        rstat->best_connected    = connected;
        rstat->best_broken       = breaks;
        rstat->best_break_pieces = break_pieces;
        rstat->deepest_row       = last_row;
        rstat->deepest_col       = last_col;
        if (rstat->best_board) *rstat->best_board = *cur_board;
        atomic_store_explicit(&rstat->best_total, n_total, memory_order_relaxed);
        if (g_ckpt_csv) {
            double now = omp_get_wtime();
            if (now >= rstat->ckpt_next) {
                rstat->ckpt_next  = now + CKPT_MIN_INTERVAL_SEC;
                rstat->ckpt_dirty = false;
                ckpt_copy = *cur_board;
                do_ckpt = true;
            } else {
                rstat->ckpt_dirty = true;
            }
        }
    }

    if (g_best_output <= 0 || !track) {
        omp_unset_lock(&g_best_lock);
        if (do_ckpt) write_checkpoint_line(&ckpt_copy, config_id_str);
        return;
    }

    int ins = *count;
    for (int i = 0; i < *count; i++) {
        if (partial_better(n_total, connected, breaks, break_pieces,
                           track[i].n_total, track[i].n_connected,
                           track[i].n_broken, track[i].n_break_pieces)) {
            ins = i; break;
        }
    }
    if (ins < g_best_output) {
        int new_count = (*count < g_best_output) ? *count + 1 : g_best_output;
        for (int i = new_count - 1; i > ins; i--) track[i] = track[i-1];
        memcpy(&track[ins].board,         cur_board,  sizeof(track[ins].board));
        memcpy(&track[ins].initial_board, init_board, sizeof(track[ins].initial_board));
        track[ins].n_total          = n_total;
        track[ins].initial_n_placed = initial_n_placed;
        track[ins].n_added          = n_added;
        track[ins].n_connected      = connected;
        track[ins].n_broken         = breaks;
        track[ins].n_break_pieces   = break_pieces;
        track[ins].deepest_row      = last_row;
        track[ins].deepest_col      = last_col;
        snprintf(track[ins].record_id, CONFIG_ID_LEN, "%s", config_id_str);
        track[ins].row_num         = row;
        *count = new_count;

        int new_floor = (*count < g_best_output) ? 0 : track[g_best_output-1].n_total;
        atomic_store_explicit(floorp, new_floor, memory_order_relaxed);
    }

    omp_unset_lock(&g_best_lock);
    if (do_ckpt) write_checkpoint_line(&ckpt_copy, config_id_str);
}

/* -- Mismatch-solution collector --------------------------------------------- */

typedef struct {
    Board board;     /* rotated frame */
    int   breaks;    /* total broken internal edges */
    int   pieces;    /* distinct pieces incident to broken edges */
} MismatchSolution;

/* In mismatch mode, complete leaves are not written immediately.  The solver
 * keeps the top --best_n complete boards at the first budget level that
 * succeeds.  Ranking is exact: fewer broken edges, then fewer break-touched
 * pieces, then deterministic board order for ties. */
typedef struct {
    bool              found;
    MismatchSolution *items;
    int               count;
    int               cap;
    uint64_t          seen;
} MismatchResult;

static int board_lex_compare(const Board *a, const Board *b) {
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *oa = &a->cell[r][c];
            const Oriented *ob = &b->cell[r][c];
            if (oa->piece_id != ob->piece_id) return (int)oa->piece_id - (int)ob->piece_id;
            if (oa->rotation != ob->rotation) return (int)oa->rotation - (int)ob->rotation;
        }
    }
    return 0;
}

static bool mismatch_solution_better_than_item(const Board *a_board,
                                               int a_breaks, int a_pieces,
                                               const MismatchSolution *b) {
    if (a_breaks != b->breaks) return a_breaks < b->breaks;
    if (a_pieces != b->pieces) return a_pieces < b->pieces;
    return board_lex_compare(a_board, &b->board) < 0;
}

static void mres_init(MismatchResult *m) {
    if (!m->items) {
        m->cap = (g_best_output > 0) ? g_best_output : 1;
        m->items = xmalloc((size_t)m->cap * sizeof(MismatchSolution));
    }
    m->found = false;
    m->count = 0;
    m->seen  = 0;
}

static void mres_free(MismatchResult *m) {
    free(m->items);
    m->items = NULL;
    m->count = m->cap = 0;
    m->found = false;
    m->seen = 0;
}

static void mres_insert_unlocked(MismatchResult *m, const Board *b,
                                   int breaks, int pieces) {
    m->found = true;

    int ins = m->count;
    for (int i = 0; i < m->count; i++) {
        if (mismatch_solution_better_than_item(b, breaks, pieces, &m->items[i])) {
            ins = i;
            break;
        }
    }
    if (ins >= m->cap) return;

    int new_count = (m->count < m->cap) ? m->count + 1 : m->cap;
    for (int i = new_count - 1; i > ins; i--) m->items[i] = m->items[i-1];
    m->items[ins].board  = *b;
    m->items[ins].breaks = breaks;
    m->items[ins].pieces = pieces;
    m->count = new_count;
}

static void mres_add(MismatchResult *m, const Board *b, int breaks, int pieces) {
    m->seen++;
    mres_insert_unlocked(m, b, breaks, pieces);
}

static void mres_merge(MismatchResult *dst, const MismatchResult *src) {
    dst->seen += src->seen;
    for (int i = 0; i < src->count; i++)
        mres_insert_unlocked(dst, &src->items[i].board,
                             src->items[i].breaks, src->items[i].pieces);
}

/* Candidate-aware MRV: count the placements that fit the board and the break
 * budget left, and choose the cell with the fewest.  This is what makes
 * --break_mode any usable for small budgets. */
#define MAX_CANDIDATES (NUM_PIECES * 4)

static int fixed_side_score(const Board *b, int r, int c) {
    int score = 0;
    if (c == 0 || b->cell[r][c-1].piece_id != EMPTY_PIECE) score++;
    if (c == PUZZLE_SIDE-1 || b->cell[r][c+1].piece_id != EMPTY_PIECE) score++;
    if (r == 0 || b->cell[r-1][c].piece_id != EMPTY_PIECE) score++;
    if (r == PUZZLE_SIDE-1 || b->cell[r+1][c].piece_id != EMPTY_PIECE) score++;
    return score;
}

#ifdef VERIFY_BREAKCOUNT
/*
 * The order collect_candidates() used to reach by sorting, and now reaches by
 * construction.  Kept as the predicate VERIFY_BREAKCOUNT asserts that ordering
 * against, so that "the classes come out sorted" is checked rather than argued.
 */
static int candidate_cmp(const void *pa, const void *pb) {
    const Candidate *a = (const Candidate *)pa;
    const Candidate *b = (const Candidate *)pb;
    if (a->breaks != b->breaks) return (int)a->breaks - (int)b->breaks;
    if (a->pid    != b->pid)    return (int)a->pid    - (int)b->pid;
    return (int)a->spin - (int)b->spin;
}
#endif

#ifdef VERIFY_BREAKCOUNT
/*
 * The per-candidate scan the bit arithmetic below replaced, kept verbatim as an
 * oracle.  Every fast-path answer is recomputed this way and any disagreement is
 * fatal, which is how the class masks and the base_avail counters were proved to
 * reproduce the old engine rather than merely to agree with it on some runs.
 * Costs roughly an order of magnitude in speed, so it is a debug build only.
 */
static int break_count_reference(const Board *b, const FcState *fc,
                                 int row, int col, int budget) {
    int n = 0;
    for (int wi = 0; wi < OMASK_WORDS; wi++) {
        uint64_t w = cellbase(row, col)->w[wi] & fc->unused4.w[wi];
        while (w) {
            int bit = wi * 64 + __builtin_ctzll(w);
            w &= w - 1;
            int br = piece_break_count(b, row, col, &g_oriented[bit >> 2][bit & 3]);
            if (br >= 1 && br <= budget) n++;
        }
    }
    return n;
}
#endif

/*
 * The fit masks of (row,col)'s ALREADY-PLACED neighbours, in the same order and
 * from the same table fc_compute_cell() uses.  An orientation lies in mask k
 * exactly when it matches that neighbour, so it breaks that edge when it does
 * not -- which is what turns a break count into bit arithmetic.  The return
 * value is the number of placed neighbours, and equals placed_neighbor_count().
 *
 * Only PLACED neighbours are listed, which is what keeps the break accounting
 * exact: an internal edge is shared by two cells and is charged exactly once, at
 * the moment the SECOND of them is filled, so summing break counts along a DFS
 * path gives the board's broken-edge total with no double counting.  An empty
 * neighbour contributes no mask, and its edge is decided later.
 */
static inline int cell_fit_masks(const Board *b, int row, int col,
                                 const OMask *fit[4]) {
    int d = 0;
    if (row+1 < PUZZLE_SIDE) { const Oriented *nb = &b->cell[row+1][col];
        if (nb->piece_id != EMPTY_PIECE) fit[d++] = &g_fit_side[0][nb->bottom]; }
    if (col+1 < PUZZLE_SIDE) { const Oriented *nb = &b->cell[row][col+1];
        if (nb->piece_id != EMPTY_PIECE) fit[d++] = &g_fit_side[1][nb->left]; }
    if (row > 0)             { const Oriented *nb = &b->cell[row-1][col];
        if (nb->piece_id != EMPTY_PIECE) fit[d++] = &g_fit_side[2][nb->top]; }
    if (col > 0)             { const Oriented *nb = &b->cell[row][col-1];
        if (nb->piece_id != EMPTY_PIECE) fit[d++] = &g_fit_side[3][nb->right]; }
    return d;
}

/*
 * Split `base` into out[0..d]: the orientations breaking exactly j of the cell's
 * d placed neighbours.  A placement's break count is d minus the number of fit
 * masks containing it, so a bit-sliced sum of the (at most four) masks -- three
 * bit planes, a half-adder chain -- classifies every one of the 1024 orientations
 * in a few word operations, where the old scan called piece_break_count() once
 * per candidate.  out[j] for j > d is not written; callers clamp to d.
 *
 * out[0] is by construction the exact-fit domain, nbmask & unused4, which is what
 * VERIFY_BREAKCOUNT cross-checks against fc->dom_count.
 */
static inline void break_class_masks(const OMask *base, const OMask *const fit[4],
                                     int d, OMask out[5]) {
    for (int wi = 0; wi < OMASK_WORDS; wi++) {
        uint64_t b = base->w[wi];
        uint64_t s0 = 0, s1 = 0, s2 = 0;      /* bit planes of the match count */
        for (int k = 0; k < d; k++) {
            uint64_t x  = fit[k]->w[wi];
            uint64_t c0 = s0 & x;  s0 ^= x;   /* half adder into plane 0 */
            uint64_t c1 = s1 & c0; s1 ^= c0;  /* carry into plane 1 */
            s2 |= c1;                          /* d <= 4, so plane 2 never carries */
        }
        for (int j = 0; j <= d; j++) {
            int m = d - j;                     /* matches that mean j breaks */
            uint64_t eq = b;
            eq &= (m & 1) ? s0 : ~s0;
            eq &= (m & 2) ? s1 : ~s1;
            eq &= (m & 4) ? s2 : ~s2;
            out[j].w[wi] = eq;
        }
    }
}

/*
 * Count frame-legal BREAK placements (1..budget) at a cell.
 *
 * A candidate can break at most one edge per placed neighbour, so when the
 * budget reaches that many, "breaks between 1 and budget" is simply every
 * frame-legal unused orientation that is not an exact fit: two counters the
 * forward-checking state keeps, no scan.  Greedy dives always qualify, and so
 * does any DFS node with four breaks left.  This matters because
 * pick_next_cell() calls it for every remaining cell at every node.
 *
 * A tighter budget still has to distinguish the break classes, and does it with
 * break_class_masks() rather than per-candidate tests.
 *
 * (row,col) must be EMPTY: the fast path subtracts dom_count, which reads
 * DOM_PLACED on a filled cell.  Both callers walk the remaining-cell list, so it
 * always is; VERIFY_BREAKCOUNT would catch a caller that stopped doing so.
 */
static int count_break_candidates_scan(const Board *b, const FcState *fc,
                                       int row, int col, int budget) {
    if (budget <= 0) return 0;

    const OMask *fit[4];
    int d = cell_fit_masks(b, row, col, fit);

    int n;
    if (budget >= d) {
        n = fc->base_avail[cell_class(row, col)] - fc_exact_count(fc, row, col);
    } else {
        OMask base = *cellbase(row, col);
        omask_and(&base, &fc->unused4);
        OMask cls[5];
        break_class_masks(&base, fit, d, cls);
        n = 0;
        for (int j = 1; j <= budget; j++) n += omask_popcount(&cls[j]);
    }

#ifdef VERIFY_BREAKCOUNT
    {
        int chk = break_count_reference(b, fc, row, col, budget);
        if (chk != n)
            fatal("VERIFY_BREAKCOUNT: (r=%d,c=%d) budget=%d placed_nb=%d fast=%d scan=%d",
                  row, col, budget, d, n, chk);
    }
#endif
    return n;
}

/* Exact MRV in strict mode.  In BREAK_ANY mode the break candidates are part
 * of the branching factor and are counted too, or a cell with one exact fit
 * and hundreds of break children would look 1-way.  In BREAK_LDS mode a cell with no exact fit
 * counts 0 while breaks are left: its forced break is placed at once, where it
 * is stuck, rather than after every cell with fewer break candidates (often
 * never, the search ending first; a dead cell never regains a fit).  So in
 * BREAK_RATCHET mode, whose exact search ends a path at that cell, and which
 * then takes it as the cell to break. */
static int mrv_cell_count(const Board *b, const FcState *fc, int r, int c, int budget) {
    int ex = fc_exact_count(fc, r, c);
    if (budget <= 0) return ex;
    if (g_break_mode == BREAK_ANY)
        return ex + count_break_candidates_scan(b, fc, r, c, budget);
    if (ex > 0 || g_break_mode == BREAK_LDS || g_break_mode == BREAK_RATCHET ||
        g_break_mode == BREAK_SCHEDULE) return ex;
    return count_break_candidates_scan(b, fc, r, c, budget);
}

/*
 * Enumerate candidate placements at (row,col), best-first: exact fits from the
 * FC index (breaks==0, ascending pid/spin),
 * then, when a mode wants them, break placements from the classic scan sorted
 * by (breaks,pid,spin).  Break candidates are gathered when the budget allows
 * AND (the cell has no exact fit, or want_breaks_if_exact - i.e. any-mode, or
 * lds-mode with discrepancies left).
 */
static int collect_candidates(const Board *b, const FcState *fc,
                              int row, int col, int remaining_budget,
                              bool want_breaks_if_exact,
                              Candidate *out, int out_cap, int *exact_count,
                              DfsStats *st, int depth) {
    int n = 0, exact = 0;

    for (int wi = 0; wi < OMASK_WORDS; wi++) {
        uint64_t w = fc->nbmask[row][col].w[wi] & fc->unused4.w[wi];
        while (w) {
            int bit = wi * 64 + __builtin_ctzll(w);
            w &= w - 1;
            if (n < out_cap) {
                out[n].pid    = (uint16_t)(bit >> 2);
                out[n].spin   = (uint8_t)(bit & 3);
                out[n].breaks = 0;
                n++;
            }
            exact++;
        }
    }

#ifdef VERIFY_INDEX
    {   /* cross-check the index-enumerated exact fits against a fresh scan */
        int chk = 0;
        int deg = cell_frame_degree(row, col);
        for (int ti = 0; ti < g_pieces_by_zero_n[deg]; ti++) {
            int pid = g_pieces_by_zero[deg][ti];
            if (used_test(b->used, pid)) continue;
            for (int spin = 0; spin < 4; spin++) {
                if ((g_piece_spin_mask[pid] & (1u << spin)) == 0) continue;
                Oriented o = make_oriented(pid, spin);
                if (piece_break_count(b, row, col, &o) == 0) {
                    bool found = false;
                    for (int i = 0; i < n && out[i].breaks == 0; i++)
                        if (out[i].pid == pid && out[i].spin == spin) { found = true; break; }
                    if (!found)
                        fatal("VERIFY_INDEX: scan fit (pid=%d,spin=%d) at (r=%d,c=%d) missing from index",
                              pid, spin, row, col);
                    chk++;
                }
            }
        }
        if (chk != exact)
            fatal("VERIFY_INDEX: (r=%d,c=%d) index has %d exact fits, scan %d",
                  row, col, exact, chk);
    }
#endif

    if (remaining_budget > 0 && (exact == 0 || want_breaks_if_exact)) {
        const OMask *fit[4];
        int d = cell_fit_masks(b, row, col, fit);

        OMask base = *cellbase(row, col);
        omask_and(&base, &fc->unused4);

        /* The scan this replaced counted one piece test per frame-legal unused
         * orientation, whether or not it ended up admissible.  That is exactly
         * popcount(base), so the reported statistics are unchanged. */
        if (st) {
            int seen = omask_popcount(&base);
            st->piece_tests[depth]    += (uint64_t)seen;
            st->rotation_tests[depth] += (uint64_t)seen;
        }

        OMask cls[5];
        break_class_masks(&base, fit, d, cls);

        /* Ascending break class, and within a class the words run low to high
         * and __builtin_ctzll low to high, so the bits arrive in ascending
         * pid*4+spin -- that is candidate_cmp()'s (breaks, pid, spin) order
         * already, and the sort the old path needed is simply gone.
         *
         * out_cap is NUM_PIECES*4, the total number of orientation bits, and the
         * exact and break classes are disjoint subsets of it, so the guard below
         * can never fire; it is kept because nothing else enforces the bound. */
        int jmax = d < remaining_budget ? d : remaining_budget;
        for (int j = 1; j <= jmax; j++) {
            for (int wi = 0; wi < OMASK_WORDS; wi++) {
                uint64_t w = cls[j].w[wi];
                while (w) {
                    int bit = wi * 64 + __builtin_ctzll(w);
                    w &= w - 1;
                    if (n < out_cap) {
                        out[n].pid    = (uint16_t)(bit >> 2);
                        out[n].spin   = (uint8_t)(bit & 3);
                        out[n].breaks = (uint8_t)j;
                        n++;
                    }
                }
            }
        }

#ifdef VERIFY_BREAKCOUNT
        {   /* out[0] must be the exact-fit domain, and the admissible break
             * candidates must be exactly what the old scan produced. */
            if (omask_popcount(&cls[0]) != fc_exact_count(fc, row, col))
                fatal("VERIFY_BREAKCOUNT: (r=%d,c=%d) class 0 has %d bits, exact count %d",
                      row, col, omask_popcount(&cls[0]), fc_exact_count(fc, row, col));
            int chk = break_count_reference(b, fc, row, col, remaining_budget);
            if (chk != n - exact)
                fatal("VERIFY_BREAKCOUNT: (r=%d,c=%d) emitted %d break candidates, scan %d",
                      row, col, n - exact, chk);
            for (int i = exact + 1; i < n; i++)
                if (candidate_cmp(&out[i-1], &out[i]) > 0)
                    fatal("VERIFY_BREAKCOUNT: (r=%d,c=%d) break candidates out of order at %d",
                          row, col, i);
        }
#endif
    }

    if (exact_count) *exact_count = exact;
    return n;
}

/* -- Dynamic cell choice ----------------------------------------------------- *
 * MRV modes choose dynamically.  Every other order, including the literal
 * 2sides/4sides sweeps built above, consumes its precomputed sequence exactly
 * as written. */

/* Choose which remaining cell (index in rem[pos..n_rem-1]) to process next. */
static inline int placed_neighbor_count(const Board *b, int r, int c);

/*
 * --order frontier: each empty cell's layer is its distance to the nearest
 * placed piece of the START board, diagonal steps counting one (so the layers
 * around a square block are square rings).  The search fills the innermost
 * unfinished layer first, and within it the cell with the fewest fits, so it
 * grows from the placed pieces outward and a layer is complete before the next
 * opens -- which is what lets --early_release R,C mean "after that cell's
 * layer".  A pure function of the start board and --frame_last: --resume
 * rebuilds it exactly.  With no placed piece every cell is layer 1, i.e. plain
 * fail-first (inner cells 1 and frame cells 2 under --frame_last).
 */
static void frontier_layers(const Board *b, int8_t layer[PUZZLE_SIDE][PUZZLE_SIDE]) {
    int q[NUM_PIECES], h = 0, t = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            bool placed = b->cell[r][c].piece_id != EMPTY_PIECE;
            layer[r][c] = placed ? 0 : -1;
            if (placed) q[t++] = r * PUZZLE_SIDE + c;
        }
    if (t == 0) {
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int c = 0; c < PUZZLE_SIDE; c++)
                layer[r][c] = (int8_t)(g_frame_last && is_frame_cell(r, c) ? 2 : 1);
        return;
    }
    while (h < t) {
        int r = q[h] / PUZZLE_SIDE, c = q[h] % PUZZLE_SIDE; h++;
        for (int dr = -1; dr <= 1; dr++)
            for (int dc = -1; dc <= 1; dc++) {
                int nr = r + dr, nc = c + dc;
                if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE) continue;
                if (layer[nr][nc] >= 0) continue;
                layer[nr][nc] = (int8_t)(layer[r][c] + 1);
                q[t++] = nr * PUZZLE_SIDE + nc;
            }
    }
    /* --frame_last: the open frame cells come after the last inner layer, in
     * their own distance order (each part is at most 15 layers deep). */
    if (g_frame_last) {
        int inner_top = 0;
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int c = 0; c < PUZZLE_SIDE; c++)
                if (!is_frame_cell(r, c) && layer[r][c] > inner_top) inner_top = layer[r][c];
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int c = 0; c < PUZZLE_SIDE; c++)
                if (is_frame_cell(r, c) && layer[r][c] > 0)
                    layer[r][c] = (int8_t)(layer[r][c] + inner_top);
    }
}

/* The frontier layers of one row, drawn once per run: '#' a placed piece, 1-9
 * then A-Z the layer of an open cell, '*' the --early_release cell (rr,rc in
 * the search frame; -1 = none).  Rows run top-down as in print_board_ascii;
 * the labels are 0-based like every (r=,c=) in the log. */
static void print_frontier_map(const char *tag, const int8_t (*layer)[PUZZLE_SIDE],
                               int rr, int rc, int release_k) {
    char buf[4096]; size_t off = 0;
    int cnt[PUZZLE_SIDE * PUZZLE_SIDE + 1] = {0}, top = 0;
    appendf(buf, sizeof(buf), &off,
            "[%s] frontier layers%s (# placed, 1-9/A-Z layer%s):\n  r\\c ",
            tag, g_rotation > 0 ? " (rotated frame)" : "",
            rr >= 0 ? ", * the --early_release cell" : "");
    for (int c = 0; c < PUZZLE_SIDE; c++) appendf(buf, sizeof(buf), &off, " %d", c % 10);
    appendf(buf, sizeof(buf), &off, "\n");
    for (int r = PUZZLE_SIDE - 1; r >= 0; r--) {
        appendf(buf, sizeof(buf), &off, "  %3d ", r);
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            int l = layer[r][c];
            if (l > 0) { cnt[l]++; if (l > top) top = l; }
            char ch = l <= 0 ? '#' : l < 10 ? (char)('0' + l) : l < 36 ? (char)('A' + l - 10) : '+';
            if (r == rr && c == rc) ch = '*';
            appendf(buf, sizeof(buf), &off, " %c", ch);
        }
        appendf(buf, sizeof(buf), &off, "\n");
    }
    appendf(buf, sizeof(buf), &off, "  layer cells:");
    for (int l = 1; l <= top; l++) appendf(buf, sizeof(buf), &off, " %d:%d", l, cnt[l]);
    if (rr >= 0) {
        int l = layer[rr][rc];
        appendf(buf, sizeof(buf), &off, "   --early_release %d,%d is in layer %d: %d cell(s)",
                g_release_row, g_release_col, l, release_k);
        if (l + 1 < top)       appendf(buf, sizeof(buf), &off, " (layers %d-%d)", l + 1, top);
        else if (l + 1 == top) appendf(buf, sizeof(buf), &off, " (layer %d)", top);
        appendf(buf, sizeof(buf), &off, " left open");
    } else if (release_k > 0) {
        appendf(buf, sizeof(buf), &off, "   --early_release %d: the last %d cell(s) stay open",
                release_k, release_k);
    }
    appendf(buf, sizeof(buf), &off, "\n");
    #pragma omp critical(stdout_print)
    { fputs(buf, stdout); fflush(stdout); }
}

static int pick_next_cell(const Board *b, const FcState *fc,
                          const Cell *rem, int n_rem, int pos,
                          OrderMode mode, int remaining_budget,
                          const int8_t (*layer)[PUZZLE_SIDE]) {
    if (mode == ORD_FRONTIER) {
        /* lds or ratchet with breaks left: a cell with no exact fit first, in
         * any layer (see mrv_cell_count), innermost then row-major; under
         * --frame_last the frame still waits for the inner cells. */
        if ((g_break_mode == BREAK_LDS || g_break_mode == BREAK_RATCHET ||
             g_break_mode == BREAK_SCHEDULE) &&
            remaining_budget > 0 && fc->zero_domains > 0) {
            bool inner_open = false;
            if (g_frame_last)
                for (int j = pos; j < n_rem && !inner_open; j++)
                    inner_open = !is_frame_cell((int)rem[j].row, (int)rem[j].col);
            int dead = -1, dead_l = INT_MAX;
            long dead_key = LONG_MAX;
            for (int j = pos; j < n_rem; j++) {
                int r = (int)rem[j].row, c = (int)rem[j].col;
                if (inner_open && is_frame_cell(r, c)) continue;
                if (fc_exact_count(fc, r, c) > 0) continue;
                long key = g_reverse ? (long)c * PUZZLE_SIDE + r : (long)r * PUZZLE_SIDE + c;
                if (layer[r][c] < dead_l || (layer[r][c] == dead_l && key < dead_key)) {
                    dead = j; dead_l = layer[r][c]; dead_key = key;
                }
            }
            if (dead >= 0) return dead;
        }
        /* The innermost unfinished layer only; in it, fewest fits, then more
         * placed neighbours (the board edge does not count), then row-major
         * (column-major with --reverse). */
        int lo = INT_MAX;
        for (int j = pos; j < n_rem; j++) {
            int l = layer[(int)rem[j].row][(int)rem[j].col];
            if (l < lo) lo = l;
        }
        int best = pos, best_eff = INT_MAX, best_nb = -1;
        long best_key = LONG_MAX;
        for (int j = pos; j < n_rem; j++) {
            int r = (int)rem[j].row, c = (int)rem[j].col;
            if (layer[r][c] != lo) continue;
            int eff = mrv_cell_count(b, fc, r, c, remaining_budget);
            int nb = placed_neighbor_count(b, r, c);
            long key = g_reverse ? (long)c * PUZZLE_SIDE + r : (long)r * PUZZLE_SIDE + c;
            if (eff < best_eff || (eff == best_eff && nb > best_nb) ||
                (eff == best_eff && nb == best_nb && key < best_key)) {
                best = j; best_eff = eff; best_nb = nb; best_key = key;
                if (best_eff == 0) break;
            }
        }
        return best;
    }
    if (mode != ORD_MRV) return pos;

    int best = pos;
    int best_eff = INT_MAX;
    int best_fixed = -1;
    long best_key = LONG_MAX;
    /* --frame_last: the frame waits while any inner cell is open. */
    bool inner_open = false;
    if (g_frame_last)
        for (int j = pos; j < n_rem && !inner_open; j++)
            inner_open = !is_frame_cell((int)rem[j].row, (int)rem[j].col);

    for (int j = pos; j < n_rem; j++) {
        int r = (int)rem[j].row, c = (int)rem[j].col;
        if (inner_open && is_frame_cell(r, c)) continue;
        int effective = mrv_cell_count(b, fc, r, c, remaining_budget);
        int fixed = fixed_side_score(b, r, c);
        /* MRV tie-break axis: row-major by default, column-major with --reverse
         * (this folds in the former --order mrv-colmajor). */
        long key = g_reverse ? (long)c * PUZZLE_SIDE + r
                             : (long)r * PUZZLE_SIDE + c;

        if (effective < best_eff ||
            (effective == best_eff && fixed > best_fixed) ||
            (effective == best_eff && fixed == best_fixed && key < best_key)) {
            best = j;
            best_eff = effective;
            best_fixed = fixed;
            best_key = key;
            if (best_eff == 0 && best_fixed == 4) break;
        }
    }
    return best;
}

static inline int placed_neighbor_count(const Board *b, int r, int c) {
    int n = 0;
    if (r+1 < PUZZLE_SIDE && b->cell[r+1][c].piece_id != EMPTY_PIECE) n++;
    if (c+1 < PUZZLE_SIDE && b->cell[r][c+1].piece_id != EMPTY_PIECE) n++;
    if (r > 0             && b->cell[r-1][c].piece_id != EMPTY_PIECE) n++;
    if (c > 0             && b->cell[r][c-1].piece_id != EMPTY_PIECE) n++;
    return n;
}

static inline bool hall_should_run(const FcState *fc, const Cell *cells,
                                   int placed_depth, int n_cells) {
    switch (g_hall_mode) {
        case HALL_ALWAYS:   return true;
        case HALL_ADAPTIVE:
            if (n_cells <= g_hall_small) return true;
            if (g_hall_stride <= 0 || placed_depth % g_hall_stride != 0) return false;
            {
                int tight = 0;
                for (int i = 0; i < n_cells; i++) {
                    int n = fc_exact_count(fc, cells[i].row, cells[i].col);
                    if (n <= HALL_TIGHT_DOMAIN && ++tight >= HALL_TIGHT_CELLS)
                        return true;
                }
            }
            return false;
        case HALL_ROOT:
        case HALL_OFF:
        default:            return false;
    }
}

/* -- Closing cut (--closing_cut) --------------------------------------------- *
 *
 * The fewest breaks the open cells must still take: every open cell gets a
 * different unused piece, chosen together for the fewest breaks against the
 * pieces placed now (an assignment problem, solved exactly; breaks between two
 * open cells are not counted, so it is a lower bound).  480 minus that and the
 * breaks so far is the reflow tool's closing score.  Hall's deficiency counts a
 * cell nothing fits as one break; this counts all of them.
 *
 * The solution also has a price for every cell (u) and piece (v): placing piece
 * j at cell i for q breaks forces at least lb + q - u[i] - v[j] in all, so most
 * candidates are dropped before they are tried, and --break_mode any with
 * --order mrv fills the cell with the fewest candidates left.
 *
 * One level per number of open cells, up to CC_MAX: a child's is its parent's
 * without one row and one column, with the rows beside the placed piece
 * recomputed and their cells assigned again.  Needs every unused piece to have a
 * cell, so whole boards only. */
#define CC_MAX 64
#define CC_NO  60                       /* "breaks" where the frame forbids it */

typedef struct {
    int      n, lb;
    uint8_t  cell[CC_MAX], pid[CC_MAX];
    int16_t  u[CC_MAX], v[CC_MAX];
    int8_t   row_of[CC_MAX], col_of[CC_MAX];
    uint8_t  cost[CC_MAX][CC_MAX];      /* the best spin's breaks */
    uint32_t spin4[CC_MAX][CC_MAX];     /* the breaks of each spin, a byte each */
} CcLevel;

static uint32_t g_cc_miss[4][NUM_COLORS][NUM_PIECES];   /* side, colour wanted */
static uint32_t g_cc_frame[9][NUM_PIECES];
static _Thread_local CcLevel *t_cc = NULL;              /* [open cells] */

static void closing_init(void) {
    for (int pid = 0; pid < NUM_PIECES; pid++)
        for (int spin = 0; spin < 4; spin++) {
            const int bit = pid * 4 + spin;
            const uint32_t one = 1u << (8 * spin);
            for (int cls = 0; cls < 9; cls++)
                if (!((g_cellbase_cls[cls].w[bit >> 6] >> (bit & 63)) & 1ULL))
                    g_cc_frame[cls][pid] += CC_NO * one;
            for (int dir = 0; dir < 4; dir++)
                for (int col = 0; col < NUM_COLORS; col++)
                    if (own_edge_toward(&g_oriented[pid][spin], dir) != col)
                        g_cc_miss[dir][col][pid] += one;
        }
}

static void cc_row(const Board *b, CcLevel *L, int i) {
    const int r = L->cell[i] / PUZZLE_SIDE, c = L->cell[i] % PUZZLE_SIDE;
    const uint32_t *base = g_cc_frame[cell_class(r, c)], *miss[4];
    int d = 0;
    for (int dir = 0; dir < 4; dir++) {
        const int nr = r + g_dr[dir], nc = c + g_dc[dir];
        if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE) continue;
        const Oriented *nb = &b->cell[nr][nc];
        if (nb->piece_id != EMPTY_PIECE) miss[d++] = g_cc_miss[dir][nb_edge_toward(nb, dir)];
    }
    for (int j = 0; j < L->n; j++) {
        const int pid = L->pid[j];
        uint32_t x = base[pid];
        for (int k = 0; k < d; k++) x += miss[k][pid];
        L->spin4[i][j] = x;
        uint8_t m = (uint8_t)x;
        for (int k = 8; k < 32; k += 8) if ((uint8_t)(x >> k) < m) m = (uint8_t)(x >> k);
        L->cost[i][j] = m;
    }
}

/* Gives row r a column by the shortest augmenting path (Hungarian method). */
static void cc_assign(CcLevel *L, int r) {
    const int n = L->n;
    int16_t slack[CC_MAX];
    int8_t  way[CC_MAX];
    uint8_t open[CC_MAX], rows[CC_MAX];
    int n_rows = 0, last = -1, row = r;
    for (int j = 0; j < n; j++) { slack[j] = INT16_MAX; open[j] = 1; }
    for (;;) {
        rows[n_rows++] = (uint8_t)row;
        const uint8_t *cost = L->cost[row];
        const int ui = L->u[row];
        int delta = INT_MAX, at = -1;
        for (int j = 0; j < n; j++) {
            if (!open[j]) continue;
            const int x = cost[j] - ui - L->v[j];
            if (x < slack[j]) { slack[j] = (int16_t)x; way[j] = (int8_t)last; }
            if (slack[j] < delta) { delta = slack[j]; at = j; }
        }
        if (delta) {
            for (int k = 0; k < n_rows; k++) L->u[rows[k]] = (int16_t)(L->u[rows[k]] + delta);
            for (int j = 0; j < n; j++)
                if (open[j]) slack[j] = (int16_t)(slack[j] - delta);
                else         L->v[j]  = (int16_t)(L->v[j] - delta);
            L->lb += delta;
        }
        open[at] = 0;
        last = at;
        if (L->row_of[at] < 0) break;
        row = L->row_of[at];
    }
    while (last >= 0) {
        const int prev = way[last], i = prev < 0 ? r : L->row_of[prev];
        L->row_of[last] = (int8_t)i;
        L->col_of[i] = (int8_t)last;
        last = prev;
    }
}

/* The level of a search's first node, from scratch.  Returns the bound (0 with
 * more than CC_MAX cells: the cut starts when that many are left). */
static int closing_root(const Board *b, const Cell *cells, int n) {
    if (n > CC_MAX) return 0;
    if (!t_cc) t_cc = xmalloc((CC_MAX + 1) * sizeof(CcLevel));
    CcLevel *L = &t_cc[n];
    L->n = n;
    L->lb = 0;
    for (int i = 0; i < n; i++) {
        L->cell[i] = (uint8_t)(cells[i].row * PUZZLE_SIDE + cells[i].col);
        L->u[i] = L->v[i] = 0;
        L->row_of[i] = L->col_of[i] = -1;
    }
    int j = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++)
        if (!used_test(b->used, pid)) {
            if (j == n) break;
            L->pid[j++] = (uint8_t)pid;
        }
    if (j != n) fatal("internal error: closing cut on %d cells and %d pieces", n, j);
    for (int i = 0; i < n; i++) cc_row(b, L, i);
    for (int i = 0; i < n; i++) cc_assign(L, i);
    return L->lb;
}

/* The level after `pid` went to (row,col), which is on the board; false when the
 * open cells need more than `room` breaks (the level is then unfinished). */
static bool closing_child(const Board *b, const Cell *cells, int n, int row, int col,
                          int pid, int room) {
    if (n >= CC_MAX) return n > CC_MAX || closing_root(b, cells, n) <= room;
    const CcLevel *P = &t_cc[n + 1];
    CcLevel *L = &t_cc[n];
    const int gone = row * PUZZLE_SIDE + col;
    int ri = 0, rj = 0;
    while (P->cell[ri] != gone) ri++;
    while (P->pid[rj] != pid) rj++;
    L->n = n;
    L->lb = 0;
    const size_t left = (size_t)rj, right = (size_t)(n - rj);
    memcpy(L->pid, P->pid, left);
    memcpy(L->pid + left, P->pid + left + 1, right);
    for (int j = 0; j < n; j++) {
        L->v[j] = P->v[j + (j >= rj)];
        L->lb += L->v[j];
        L->row_of[j] = -1;
    }
    for (int i = 0; i < n; i++) {
        const int p = i + (i >= ri), x = P->cell[p];
        L->cell[i] = (uint8_t)x;
        const int far = abs(x / PUZZLE_SIDE - row) + abs(x % PUZZLE_SIDE - col);
        if (far == 1) cc_row(b, L, i);
        else {
            memcpy(L->cost[i], P->cost[p], left);
            memcpy(L->cost[i] + left, P->cost[p] + left + 1, right);
            memcpy(L->spin4[i], P->spin4[p], left * sizeof(uint32_t));
            memcpy(L->spin4[i] + left, P->spin4[p] + left + 1, right * sizeof(uint32_t));
        }
        L->u[i] = P->u[p];
        L->lb += L->u[i];
        L->col_of[i] = -1;
        const int pj = P->col_of[p];
        if (pj == rj) continue;
        const int j = pj - (pj > rj);
        if (L->cost[i][j] == L->u[i] + L->v[j]) {
            L->col_of[i] = (int8_t)j;
            L->row_of[j] = (int8_t)i;
        }
    }
    for (int i = 0; i < n && L->lb <= room; i++)
        if (L->col_of[i] < 0) cc_assign(L, i);
    return L->lb <= room;
}

/* --break_mode any, --order mrv: the open cell with the fewest candidates the
 * cut leaves (index in rem), ties as pick_next_cell(); -1 when one has none. */
static int closing_pick(const Board *b, const Cell *rem, int n_rem, int pos, int room) {
    const CcLevel *L = &t_cc[n_rem - pos];
    bool inner_open = false;
    if (g_frame_last)
        for (int j = pos; j < n_rem && !inner_open; j++)
            inner_open = !is_frame_cell((int)rem[j].row, (int)rem[j].col);
    int best = -1, best_n = INT_MAX, best_fixed = -1;
    long best_key = LONG_MAX;
    for (int i = 0; i < L->n; i++) {
        const int r = L->cell[i] / PUZZLE_SIDE, c = L->cell[i] % PUZZLE_SIDE;
        const int most = room - L->lb + L->u[i];
        int n = 0;
        for (int j = 0; j < L->n; j++) {
            const int lim = most + L->v[j];
            if (L->cost[i][j] > lim) continue;
            const uint32_t x = L->spin4[i][j];
            for (int k = 0; k < 32; k += 8) n += (int)(uint8_t)(x >> k) <= lim;
        }
        if (n == 0) return -1;
        if (inner_open && is_frame_cell(r, c)) continue;
        if (n > best_n) continue;
        const int fixed = fixed_side_score(b, r, c);
        const long key = g_reverse ? (long)c * PUZZLE_SIDE + r : (long)r * PUZZLE_SIDE + c;
        if (n < best_n || fixed > best_fixed || (fixed == best_fixed && key < best_key)) {
            best = L->cell[i]; best_n = n; best_fixed = fixed; best_key = key;
        }
    }
    for (int j = pos; j < n_rem; j++)
        if ((int)rem[j].row * PUZZLE_SIDE + (int)rem[j].col == best) return j;
    return -1;
}

/* Drops the candidates of (row,col) that force more than `room` breaks. */
static int closing_filter(int n_open, int row, int col, int room, Candidate *cand, int n_cand) {
    const CcLevel *L = &t_cc[n_open];
    int lim[NUM_PIECES], i = 0, m = 0;
    while (L->cell[i] != row * PUZZLE_SIDE + col) i++;
    for (int j = 0; j < L->n; j++) lim[L->pid[j]] = room - L->lb + L->u[i] + L->v[j];
    for (int k = 0; k < n_cand; k++)
        if ((int)cand[k].breaks <= lim[cand[k].pid]) cand[m++] = cand[k];
    return m;
}

/* -- Greedy dive (stuck mode, and the ratchet's rollouts) ---------------------- *
 *
 * One descent, no backtracking: pick a cell, place a piece, never reconsider.
 * Kept apart from tail_dfs() so a change here cannot perturb the proof engines.
 *
 * It always completes: each cell takes pieces of its own frame type, and the
 * type counts balance (4 corners, 56 edges, 196 inner), so the chosen cell
 * always has a candidate -- at worst one that breaks edges.  No completion cut
 * runs: every branch completes by construction.
 *
 * Cell choice defers breaking: the most constrained cell that still has an
 * exact fit; only when every cell is stuck, the stuck cell with the fewest
 * break candidates.  Dives differ only by random tie-breaking, which is enough:
 * practically every dive gives a distinct board.  More dives therefore sample
 * the tail of one distribution, and best-of-N improves only logarithmically;
 * moving the median takes a better policy (lcv_pick()), not more samples.
 */
#define DIVE_BREAK_CAP 4   /* a cell has at most 4 neighbours, so no placement can
                            * break more than 4 edges: this is "unlimited" here */

/* Candidates scored at one cell (4, 8 and 16 did the same; the cheap end). */
#define LCV_CAP 8

/*
 * Least-constraining-value ordering: which piece, once the cell is chosen.
 * Each candidate (up to LCV_CAP, sampled when more) is played with
 * dfs_place(), the forward-checking state read back, and the move undone.
 * Ranking is lexicographic, with no weights to tune:
 *
 *   1. fewest broken edges          - constant inside a class, first for safety
 *   2. fewest zero-domain cells     - did this move strand a cell
 *   3. largest neighbour domain sum - how much room did it leave
 *
 * Ties break uniformly, so dives stay diverse.  It costs about twice a plain
 * dive and still wins at equal time (1-2 matched edges per board).  Two
 * variants did worse and are absent: a Boltzmann draw over the rank, and
 * accepting the next break class too.
 */
static int lcv_pick(Board *b, FcState *fc, int row, int col,
                    const Candidate *cand, int lo, int hi, RNG *rng) {
    const int n = hi - lo;
    const int cap = n < LCV_CAP ? n : LCV_CAP;
    int best = -1, b_brk = 0, b_zd = 0, b_nb = 0;
    uint32_t ties = 0;

    for (int k = 0; k < cap; k++) {
        /* Score the whole class when it is small.  A forced break can offer
         * hundreds of candidates; sample instead of scoring them all. */
        const int ci = (n <= cap) ? lo + k
                                  : lo + (int)rng_uniform(rng, (uint32_t)n);

        dfs_place(b, fc, row, col, (int)cand[ci].pid, (int)cand[ci].spin);
        int nb = 0;
        for (int dir = 0; dir < 4; dir++) {
            int nr = row + g_dr[dir], nc = col + g_dc[dir];
            if (nr >= 0 && nr < PUZZLE_SIDE && nc >= 0 && nc < PUZZLE_SIDE &&
                b->cell[nr][nc].piece_id == EMPTY_PIECE)
                nb += fc_exact_count(fc, nr, nc);
        }
        const int brk = (int)cand[ci].breaks, zd = (int)fc->zero_domains;
        dfs_unplace(b, fc, row, col);

        /* Spelled out rather than subtracted: an INT_MAX sentinel would make
         * the first comparison signed overflow. */
        const bool better = best < 0 || brk < b_brk ||
                            (brk == b_brk && (zd < b_zd ||
                             (zd == b_zd && nb > b_nb)));
        const bool same   = best >= 0 && brk == b_brk && zd == b_zd && nb == b_nb;
        if (better) { b_brk = brk; b_zd = zd; b_nb = nb; best = ci; ties = 1; }
        else if (same && rng_uniform(rng, ++ties) == 0) best = ci;
    }
    return best;
}

static void greedy_dive(Board *b, FcState *fc, const Cell *cells, int n_cells,
                        RNG *rng) {
    Cell rem[MAX_SEQ_LEN];
    memcpy(rem, cells, (size_t)n_cells * sizeof(Cell));

    /* Reservoir sampling over ties: every candidate cell tying the current best
     * key replaces the incumbent with probability 1/seen, giving a uniform pick
     * in one pass and no scratch array. */
    for (int pos = 0; pos < n_cells; pos++) {
        int sel = -1, best_ex = INT_MAX, ties = 0;

        for (int j = pos; j < n_cells; j++) {
            int ex = fc_exact_count(fc, rem[j].row, rem[j].col);
            if (ex == 0) continue;                    /* stuck: consider only if nothing else */
            if (ex < best_ex) { best_ex = ex; sel = j; ties = 1; }
            else if (ex == best_ex && rng_uniform(rng, (uint32_t)++ties) == 0) sel = j;
        }

        if (sel < 0) {
            /* Every remaining cell is stuck.  Break where the commitment is
             * narrowest; the scan is expensive, so it runs only in this case. */
            int best_n = INT_MAX;
            ties = 0;
            for (int j = pos; j < n_cells; j++) {
                int n = count_break_candidates_scan(b, fc, rem[j].row, rem[j].col,
                                                    DIVE_BREAK_CAP);
                if (n <= 0) continue;
                if (n < best_n) { best_n = n; sel = j; ties = 1; }
                else if (n == best_n && rng_uniform(rng, (uint32_t)++ties) == 0) sel = j;
            }
            if (sel < 0) sel = pos;   /* unreachable by the type-balance argument */
        }

        if (sel != pos) { Cell t = rem[pos]; rem[pos] = rem[sel]; rem[sel] = t; }
        int row = rem[pos].row, col = rem[pos].col;

        /* The cell selector only lands on a stuck cell when every remaining cell
         * is stuck, so a nonzero budget here is requested exactly when breaking
         * is forced.  A zero budget keeps collect_candidates() on its cheap
         * exact-fit path. */
        const bool must_break = (fc_exact_count(fc, row, col) == 0);

        Candidate cand[MAX_CANDIDATES];
        int exact_count = 0;
        int n_cand = collect_candidates(b, fc, row, col,
                                        must_break ? DIVE_BREAK_CAP : 0,
                                        false, cand, MAX_CANDIDATES,
                                        &exact_count, NULL, 0);

        /* collect_candidates() returns exact fits first, then break candidates
         * sorted ascending by break count.  Choose uniformly inside the best
         * class: the exact fits when there are any, otherwise the minimal-break
         * group. */
        int lo = 0, hi = 0;
        if (!must_break && exact_count > 0) {
            lo = 0; hi = exact_count;
        } else {
            lo = exact_count;                       /* first break candidate */
            if (lo >= n_cand) { lo = 0; hi = n_cand; }   /* nothing broke: take what we have */
            else {
                int min_br = cand[lo].breaks;
                hi = lo;
                while (hi < n_cand && cand[hi].breaks == min_br) hi++;
            }
        }
        if (hi <= lo) { lo = 0; hi = n_cand; }
        if (hi <= lo) return;    /* type balance says this cannot happen */

        int pick = (g_lcv && hi - lo > 1)
                 ? lcv_pick(b, fc, row, col, cand, lo, hi, rng)
                 : lo + (int)rng_uniform(rng, (uint32_t)(hi - lo));
        dfs_place(b, fc, row, col, (int)cand[pick].pid, (int)cand[pick].spin);
    }
}

/* Cheap order-independent fingerprint of a finished board, used only to count how
 * many DISTINCT boards a batch of dives produced.  Collisions would understate
 * diversity slightly; at 64 bits over a few million dives that is negligible. */
static uint64_t dive_fingerprint(const Board *b) {
    uint64_t h = 1469598103934665603ULL;          /* FNV-1a offset basis */
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            h ^= (uint64_t)(uint16_t)b->cell[r][c].piece_id;
            h *= 1099511628211ULL;
            h ^= (uint64_t)b->cell[r][c].rotation;
            h *= 1099511628211ULL;
        }
    return h;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static int cmp_int_asc(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

/* Summary of one record's batch of dives, reported on the [dive] line. */
typedef struct {
    long long dives;        /* dives actually run (may be < requested on timeout) */
    long long distinct;     /* distinct finished boards - the diversity check */
    int  best_breaks;
    int  median_breaks;
    int  worst_breaks;
    double seconds;
} DiveStats;

/*
 * Run --restarts independent greedy dives and keep the best boards.
 *
 * Parallelism here is the safe kind: dives share nothing.  Each thread owns its
 * Board, FcState, RNG and MismatchResult, and the per-thread results are merged
 * once at the end.  Nothing is written to rstat or the global top-N tracks from
 * inside the loop - try_update_best() takes the process-wide g_best_lock, and
 * calling it a million times would serialize the whole run.  Only the winning
 * board goes through it, from the caller.
 */
static void run_greedy_restarts(const Board *base, const Cell *seq, int n_seq,
                                uint64_t rec_index, double deadline,
                                MismatchResult *mres, DiveStats *ds) {
    const long long n_want = g_stuck_restarts > 0 ? g_stuck_restarts : 1;
    double t_start = omp_get_wtime();

    uint64_t *fp = xmalloc((size_t)n_want * sizeof(uint64_t));
    int      *br = xmalloc((size_t)n_want * sizeof(int));

    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    if ((long long)nt > n_want) nt = (int)n_want;

    /* Every restart starts from the same board, so build the forward-checking
     * state once and copy it (FcState holds no pointers into the board). */
    FcState fc_proto;
    fc_init(&fc_proto, base);

    #pragma omp parallel num_threads(nt)
    {
        Board b;
        FcState fc;
        MismatchResult tmres = {0};
        mres_init(&tmres);

        #pragma omp for schedule(static)
        for (long long i = 0; i < n_want; i++) {
            /* One shared absolute deadline; a dive is sub-millisecond, so
             * checking once per dive is fine-grained enough. */
            if (g_stop || (deadline > 0.0 && omp_get_wtime() > deadline)) { fp[i] = 0; br[i] = -1; continue; }

            RNG rng = rng_for(g_rng_master, rec_index, (uint64_t)i);
            b = *base;
            fc = fc_proto;
            greedy_dive(&b, &fc, seq, n_seq, &rng);

            /* The type-balance argument says a dive cannot fail to fill every
             * cell.  Check it rather than trust it: the cost is trivial next to
             * the dive, and a silent short board would corrupt the statistics
             * and be written out as if it were a completion. */
            if (board_count_placed(&b) != NUM_PIECES)
                fatal("internal error: greedy dive %lld left %d/%d cells empty",
                      i, NUM_PIECES - board_count_placed(&b), NUM_PIECES);

            int breaks = 0, pieces = 0;
            board_break_stats(&b, &breaks, &pieces);
            fp[i] = dive_fingerprint(&b);
            br[i] = breaks;
            mres_add(&tmres, &b, breaks, pieces);
        }

        #pragma omp critical(dive_mres_merge)
        { mres_merge(mres, &tmres); }
        mres_free(&tmres);
    }

    /* Compact out any dives skipped by the deadline, then summarize. */
    long long n = 0;
    for (long long i = 0; i < n_want; i++)
        if (br[i] >= 0) { br[n] = br[i]; fp[n] = fp[i]; n++; }

    ds->dives = n;
    ds->seconds = omp_get_wtime() - t_start;
    if (n > 0) {
        qsort(br, (size_t)n, sizeof(int), cmp_int_asc);
        ds->best_breaks   = br[0];
        ds->median_breaks = br[n / 2];
        ds->worst_breaks  = br[n - 1];
        qsort(fp, (size_t)n, sizeof(uint64_t), cmp_u64);
        long long uniq = 1;
        for (long long i = 1; i < n; i++) if (fp[i] != fp[i-1]) uniq++;
        ds->distinct = uniq;
    } else {
        ds->best_breaks = ds->median_breaks = ds->worst_breaks = -1;
        ds->distinct = 0;
    }
    free(fp); free(br);
}

/* -- Recursive DFS ------------------------------------------------------------ */

static _Thread_local uint64_t g_tls_nodes = 0;  /* per-thread node counter for time checks */

/*
 * Dedicated exact side-growth DFS.
 *
 * This is intentionally separate from tail_dfs(): 2sides/4sides are partial-
 * construction experiments, not completion-feasibility searches.  They use the
 * fixed geometric sequence produced by build_side_sequence(), accept only exact
 * placements, never invoke FC zero-domain, colour/parity, or Hall completion
 * prunes, and defer a selected cell when its exact domain is empty.  Keeping the
 * implementation separate prevents a future change to the ordinary solver from
 * silently reintroducing the four-piece hard-prune failure.
 */
static void side_dfs(Board *b, FcState *fc, Cell *seq, int n_seq, int pos,
                     int base_depth, int connected_so_far, int added_so_far,
                     const SearchCtx *cx, uint64_t *local_solutions,
                     DfsStats *st, MismatchResult *mres) {
    if (!order_is_side_growth(cx->mode))
        fatal("internal error: dedicated side DFS called for order %s",
              order_name(cx->mode));
    /* ratchet: the board may carry the breaks committed so far; the search
     * itself still places exact fits only. */
    if ((cx->k_budget != 0 || cx->input_breaks != 0) && g_break_mode != BREAK_RATCHET)
        fatal("internal error: side growth requires an exact zero-break board");
    if (search_stop_requested(cx->live)) return;
    if (((++g_tls_nodes) & (NODE_TICK_BATCH - 1ULL)) == 0) {
        search_node_tick(cx);
        if (search_stop_requested(cx->live)) return;
    }
    if (cx->node_count && ++*cx->node_count > cx->node_cap) {
        search_request_stop(cx->live, STOP_TIMEOUT);
        return;
    }

    int depth = base_depth + pos;
    if (depth > MAX_SEQ_LEN) fatal("side DFS depth exceeds MAX_SEQ_LEN=%d", MAX_SEQ_LEN);

    if (cx->rstat) {
        int upper = cx->initial_n_placed + added_so_far + (n_seq - pos);
        int best_snapshot = atomic_load_explicit(&cx->rstat->best_total,
                                                 memory_order_relaxed);
        if (upper < best_snapshot) return;
    }

    st->visits[depth]++;
    if (depth > st->max_depth_entered) st->max_depth_entered = depth;

    if (pos == n_seq) {
        if (g_stop_active ? band_is_complete(b)
                          : board_count_placed(b) == NUM_PIECES) {
            if (!claim_complete_solution(cx->live)) return;
            st->completed_leaves++;
            (*local_solutions)++;
            write_solution(b, cx->config_id, cx->row);
            if (cx->collect) {
                int br = 0, pcs = 0;
                board_break_stats(b, &br, &pcs);
                mres_add(mres, b, br, pcs);
            }
        }
        return;
    }

    const int row = (int)seq[pos].row;
    const int col = (int)seq[pos].col;
    Candidate cand[MAX_CANDIDATES];
    int exact_count = 0;
    int n_cand = collect_candidates(b, fc, row, col, 0, false,
                                    cand, MAX_CANDIDATES, &exact_count,
                                    st, depth);
    if (n_cand != exact_count)
        fatal("internal error: side search generated mismatch candidates");

    uint64_t children = 0;
    for (int i = 0; i < n_cand && !search_stop_requested(cx->live); i++) {
        if (cand[i].breaks != 0)
            fatal("internal error: nonzero-break candidate in side search");

        const int adj = placed_neighbor_count(b, row, col);
        const int new_connected = connected_so_far + adj;
        dfs_place(b, fc, row, col, (int)cand[i].pid, (int)cand[i].spin);
        st->fit_ok[depth]++;
        if (depth + 1 > st->max_placed_attempted)
            st->max_placed_attempted = depth + 1;

        const int new_added = added_so_far + 1;
        const int n_total = cx->initial_n_placed + new_added;
        try_update_best(b, cx->initial_board, cx->initial_n_placed,
                        n_total, new_added, new_connected, cx->input_breaks,
                        row, col, cx->config_id, cx->row, cx->rstat,
                        cx->k_budget == 0);

        st->recursed[depth]++;
        children++;
        side_dfs(b, fc, seq, n_seq, pos + 1, base_depth,
                 new_connected, new_added, cx,
                 local_solutions, st, mres);
        dfs_unplace(b, fc, row, col);
    }

    if (children == 0 && !search_stop_requested(cx->live)) {
        /* The selected geometric target is blocked.  It is deliberately left
         * empty while the sweep proceeds to the next row/side target. */
        stats_note_dead(st, depth, row, col);
        side_dfs(b, fc, seq, n_seq, pos + 1, base_depth,
                 connected_so_far, added_so_far, cx,
                 local_solutions, st, mres);
    }
}

/* --break_mode schedule, restart r > 0: shuffle each break class of a
 * candidate list (the classes stay in ascending order, so exact fits still come
 * first).  The stream is keyed on the restart's seed and the path to this node
 * alone, so a resumed search sees the same lists as the search it continues. */
static void sched_shuffle(Candidate *cand, int n, const SchedState *ss, int pos) {
    RNG rng = rng_for(ss->seed, ss->path_hash[pos], (uint64_t)pos);
    for (int a = 0; a < n; ) {
        int z = a + 1;
        while (z < n && cand[z].breaks == cand[a].breaks) z++;
        for (int i = z - 1; i > a; i--) {
            int j = a + (int)rng_uniform(&rng, (uint32_t)(i - a + 1));
            Candidate t = cand[i]; cand[i] = cand[j]; cand[j] = t;
        }
        a = z;
    }
}

/* The placed neighbour of (r,c) whose shared edge piece `pid` at `spin` would
 * break (the first one; -1,-1 if none). */
static void sched_broken_neighbour(const Board *b, int r, int c, int pid, int spin,
                                   int *br, int *bc) {
    const Oriented *o = &g_oriented[pid][spin & 3];
    *br = *bc = -1;
    for (int dir = 0; dir < 4; dir++) {
        int nr = r + g_dr[dir], nc = c + g_dc[dir];
        if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE) continue;
        const Oriented *nb = &b->cell[nr][nc];
        if (nb->piece_id == EMPTY_PIECE) continue;
        if (own_edge_toward(o, dir) != nb_edge_toward(nb, dir)) { *br = nr; *bc = nc; return; }
    }
}

/*
 * Generic tail DFS for every order except 2sides/4sides.  In --jump mode, a
 * selected cell with no legal candidate is deferred and search continues in
 * independent gaps.  The dedicated side_dfs() above handles the two geometric
 * side-growth experiments.  FcState mirrors the board through
 * dfs_place/dfs_unplace.
 */
static void tail_dfs(Board *b, FcState *fc, Cell *rem, int n_rem, int pos,
                     int base_depth, int breaks_so_far, int connected_so_far,
                     int added_so_far, int disc_used, const SearchCtx *cx,
                     uint64_t *local_solutions, DfsStats *st,
                     MismatchResult *mres) {
    if (order_is_side_growth(cx->mode))
        fatal("internal error: side-growth order entered generic DFS");
    const bool soft_completion = g_jump;
    /* --resume: a stop seen on entry leaves this node unsearched, so the next
     * run re-enters it; resume_capture() records the path that leads here. */
    ResumeCursor *rc = cx->resume;
    if (search_stop_requested(cx->live)) { resume_capture(rc, b, rem, pos, false); return; }
    if (((++g_tls_nodes) & (NODE_TICK_BATCH - 1ULL)) == 0) {
        search_node_tick(cx);
        if (search_stop_requested(cx->live)) { resume_capture(rc, b, rem, pos, false); return; }
    }
    /* The ratchet's and the schedule's node caps.  A resumed schedule search
     * re-enters the path it stopped on without counting it again (those nodes
     * were counted the first time), so the cap ends it where one run would. */
    if (cx->node_count && !(rc && rc->following && pos < rc->n_in) &&
        ++*cx->node_count > cx->node_cap) {
        search_request_stop(cx->live, STOP_TIMEOUT);
        return;
    }

    int depth = base_depth + pos;
    if (depth > MAX_SEQ_LEN) fatal("DFS depth exceeds MAX_SEQ_LEN=%d", MAX_SEQ_LEN);

    if (cx->rstat) {
        int upper = cx->initial_n_placed + added_so_far + (n_rem - pos);
        int best_snapshot = atomic_load_explicit(&cx->rstat->best_total, memory_order_relaxed);
        if (upper < best_snapshot) return;
    }

    st->visits[depth]++;
    if (depth > st->max_depth_entered) st->max_depth_entered = depth;

    /* The leaf: the end of the sequence, or the --early_release gate before it.
     * A released board needs no completeness test -- --jump is refused with the
     * option, so every position before the gate holds a placed piece. */
    if (pos == search_gate(n_rem, cx->release)) {
        if (rc) rc->following = false;          /* the input path ends here */
        if (release_on() ||
            (g_stop_active ? band_is_complete(b)
                           : board_count_placed(b) == NUM_PIECES)) {
            if (cx->sched) {
                /* schedule: no --max_emitted stop; the search goes on below
                 * a ceiling of this board's breaks minus one. */
                int br = 0, pcs = 0;
                board_break_stats(b, &br, &pcs);
                st->completed_leaves++;
                (*local_solutions)++;
                write_solution(b, cx->config_id, cx->row);
                mres_add(mres, b, br, pcs);
                cx->sched->completions++;
                if (br - 1 < cx->sched->cap) cx->sched->cap = br - 1;
                return;
            }
            if (!claim_complete_solution(cx->live)) return;
            st->completed_leaves++;
            (*local_solutions)++;
            write_solution(b, cx->config_id, cx->row);
            if (cx->collect) {
                int br = 0, pcs = 0;
                board_break_stats(b, &br, &pcs);
                mres_add(mres, b, br, pcs);
            }
            /* This leaf was the --max_emitted'th board: the next run goes on
             * from the leaf after it. */
            if (search_stop_requested(cx->live)) resume_capture(rc, b, rem, pos, true);
        }
        return;
    }

    /* cap: the ceiling the completion cuts use; step_budget: the breaks a
     * candidate here may add.  They differ only under --break_mode schedule,
     * whose breaks unlock as the tail fills and whose ceiling falls. */
    int cap = cx->sched ? cx->sched->cap : cx->k_budget;
    int remaining_budget = cap - breaks_so_far;
    if (remaining_budget < 0) return;
    int step_budget = remaining_budget;
    if (cx->sched) {
        int u = (int)cx->sched->unlock[added_so_far] - breaks_so_far;
        if (u < step_budget) step_budget = u < 0 ? 0 : u;
    }

    const bool closing = cx->closing && n_rem - pos <= CC_MAX;
    int sel = closing && g_break_mode == BREAK_ANY && cx->mode == ORD_MRV
            ? closing_pick(b, rem, n_rem, pos, remaining_budget)
            : pick_next_cell(b, fc, rem, n_rem, pos, cx->mode, step_budget,
                             cx->layer);
    if (sel < 0) {
        stats_note_dead(st, depth, -1, -1);
        return;
    }
    if (sel != pos) { Cell t = rem[pos]; rem[pos] = rem[sel]; rem[sel] = t; }

    int row = (int)rem[pos].row;
    int col = (int)rem[pos].col;
    Candidate cand[MAX_CANDIDATES];
    int exact_count = 0;
    bool want_breaks_if_exact =
        (g_break_mode == BREAK_ANY) ||
        ((g_break_mode == BREAK_LDS || g_break_mode == BREAK_SCHEDULE) &&
         disc_used < cx->lds_D);
    /* ratchet: between breaks the search is exact; the cell choice above and
     * the cuts below still see the whole remaining budget (run_ratchet()). */
    int n_cand = collect_candidates(b, fc, row, col,
                                    cx->exact_only ? 0 : step_budget,
                                    want_breaks_if_exact,
                                    cand, MAX_CANDIDATES, &exact_count, st, depth);
    if (closing)
        n_cand = closing_filter(n_rem - pos, row, col, remaining_budget, cand, n_cand);
    if (cx->sched && cx->sched->seed) sched_shuffle(cand, n_cand, cx->sched, pos);

    int required_break = -1;
    if (g_break_mode == BREAK_STUCK) {
        if (exact_count > 0) {
            required_break = 0;
        } else {
            for (int i = 0; i < n_cand; i++) {
                if (cand[i].breaks > 0) { required_break = cand[i].breaks; break; }
            }
        }
    }

    /* --resume: while the input path is being re-placed, start this node's loop
     * at the path's candidate (or just after it, for the last entry of an
     * at=PATH+), skipping the siblings an earlier run already searched.  The
     * candidate order is the one the earlier run used -- that is what the
     * identifier format relies on -- so a piece missing from the list means the
     * identifier does not belong to this board, and the record stops. */
    int i_start = 0;
    bool follow_here = false;
    if (rc && rc->following) {
        if (pos >= rc->n_in) {
            rc->following = false;
        } else {
            int at = -1;
            for (int i = 0; i < n_cand; i++)
                if ((int)cand[i].pid * 4 + (int)cand[i].spin == (int)rc->in[pos]) { at = i; break; }
            if (at < 0) {
                rc->mismatch = true;
                rc->mismatch_depth = pos;
                rc->captured = true;            /* no position to write */
                rc->following = false;
                search_request_stop(cx->live, STOP_RESUME_MISMATCH);
            } else if (pos == rc->n_in - 1 && rc->in_after) {
                rc->following = false;
                i_start = at + 1;
            } else {
                i_start = at;
                follow_here = true;
            }
        }
    }

    uint64_t children = 0;
    for (int i = i_start; i < n_cand && !search_stop_requested(cx->live); i++) {
        if (follow_here && i > i_start) { rc->following = false; follow_here = false; }
        if (cx->sched) {
            /* A completion below may have lowered the ceiling since this node
             * was entered; the classes are in ascending order. */
            cap = cx->sched->cap;
            if (breaks_so_far + (int)cand[i].breaks > cap) break;
        }
        if ((int)cand[i].breaks > step_budget) continue;
        int new_disc = disc_used;
        if (g_break_mode == BREAK_STUCK) {
            if ((int)cand[i].breaks != required_break) continue;
        } else if ((g_break_mode == BREAK_LDS || g_break_mode == BREAK_SCHEDULE) &&
                   cand[i].breaks > 0 && exact_count > 0) {
            if (disc_used >= cx->lds_D) break;
            new_disc = disc_used + 1;
        }
        /* schedule, E555_SCHED_ISOLATED=1: breaks stay isolated -- one broken
         * edge per candidate, and not against a cell that already carries one
         * (Blackwood's rule).  Off by default: on E555 tails the rows below
         * already carry breaks and the last pieces often break two edges, so
         * the rule left the top 2 rows of data/best_465.csv with no completion
         * at all, where the search finds the proved minimum (15) in 0.1 s. */
        int brk_r = -1, brk_c = -1;
        if (cx->sched && cand[i].breaks > 0 && g_sched_isolated) {
            if (cand[i].breaks > 1) continue;
            sched_broken_neighbour(b, row, col, (int)cand[i].pid, (int)cand[i].spin,
                                   &brk_r, &brk_c);
            if (brk_r < 0 || cx->sched->cell_brk[brk_r][brk_c] > 0) continue;
        }

        int adj = placed_neighbor_count(b, row, col);
        int new_breaks = breaks_so_far + (int)cand[i].breaks;
        int new_connected = connected_so_far + adj - (int)cand[i].breaks;
        dfs_place(b, fc, row, col, (int)cand[i].pid, (int)cand[i].spin);
        if (brk_r >= 0) {
            cx->sched->cell_brk[row][col]++;
            cx->sched->cell_brk[brk_r][brk_c]++;
        }
        if (cx->sched)
            cx->sched->path_hash[pos + 1] =
                splitmix64(cx->sched->path_hash[pos] ^
                           ((uint64_t)(cand[i].pid * 4u + cand[i].spin + 1u) *
                            0x9E3779B97F4A7C15ULL));
        st->fit_ok[depth]++;
        if (depth + 1 > st->max_placed_attempted) st->max_placed_attempted = depth + 1;

        int new_added = added_so_far + 1;
        int n_total = cx->initial_n_placed + new_added;
        bool viable = true;

        /* In classic mode a saved partial must itself survive every sound
         * completion prune, so no written board is one already proved dead. */
        if (!soft_completion) {
            if (fc->zero_domains > cap - new_breaks) {
                st->fc_rejects[depth]++;
                viable = false;
            }
            if (viable && cx->closing &&
                !closing_child(b, rem + pos + 1, n_rem - pos - 1, row, col,
                               (int)cand[i].pid, cap - new_breaks)) {
                st->closing_rejects[depth]++;
                viable = false;
            }
            /* The deficit moves only near the frame, the budget only on a
             * break; the record root (and k_start) covers the rest. */
            if (viable && g_edge_supply &&
                (cand[i].breaks > 0 || near_frame_cell(row, col)) &&
                edge_supply_deficit(b) > cap - new_breaks) {
                st->edge_rejects[depth]++;
                viable = false;
            }
            if (viable && g_colour_count) {
                FeasIssue issue;
                if (!remaining_feasibility_ex(b, fc, &issue,
                                              cap - new_breaks)) {
                    st->parity_rejects[depth]++;
                    viable = false;
                }
            }
            int n_left = n_rem - pos - 1;
            if (viable && hall_should_run(fc, rem + pos + 1, depth + 1, n_left)) {
                st->hall_calls[depth]++;
                if (hall_prune(fc, rem + pos + 1, n_left,
                               cap - new_breaks, NULL)) {
                    st->hall_rejects[depth]++;
                    viable = false;
                }
            }
        }

        if (viable || soft_completion) {
            try_update_best(b, cx->initial_board, cx->initial_n_placed,
                            n_total, new_added, new_connected, new_breaks,
                            row, col, cx->config_id, cx->row, cx->rstat,
                            cx->k_budget == 0);
            st->recursed[depth]++;
            children++;
            tail_dfs(b, fc, rem, n_rem, pos + 1, base_depth,
                     new_breaks, new_connected, new_added, new_disc,
                     cx, local_solutions, st, mres);
        }
        dfs_unplace(b, fc, row, col);
        if (brk_r >= 0) {
            cx->sched->cell_brk[row][col]--;
            cx->sched->cell_brk[brk_r][brk_c]--;
        }
    }

    if (children == 0 && !search_stop_requested(cx->live)) {
        stats_note_dead(st, depth, row, col);
        if (soft_completion) {
            tail_dfs(b, fc, rem, n_rem, pos + 1, base_depth,
                     breaks_so_far, connected_so_far, added_so_far, disc_used,
                     cx, local_solutions, st, mres);
        }
    }

    if (sel != pos) { Cell t = rem[pos]; rem[pos] = rem[sel]; rem[sel] = t; }
}

/* -- Split-frontier search-parallel DFS --------------------------------------- */

typedef struct {
    Board b;
    Cell  rem[MAX_SEQ_LEN];
    int   n_rem;
    int   pos;
    int   base_depth;
    int   breaks;
    int   connected;
    int   added;
    int   disc;    /* lds discrepancies spent along the prefix */
} AfoWorkItem;

typedef struct {
    AfoWorkItem *items;
    int count;
    int cap;
    int target;
    int max_pos;
} AfoFrontier;

static void afo_frontier_init(AfoFrontier *fr, int target) {
    fr->items = NULL;
    fr->count = 0;
    fr->cap = 0;
    fr->target = target > 0 ? target : 1;
    fr->max_pos = 0;
}

static void afo_frontier_free(AfoFrontier *fr) {
    free(fr->items);
    fr->items = NULL;
    fr->count = fr->cap = fr->target = fr->max_pos = 0;
}

static void afo_frontier_emit(AfoFrontier *fr, const Board *b, const Cell *rem,
                              int n_rem, int pos, int base_depth,
                              int breaks, int connected, int added, int disc) {
    if (fr->count == fr->cap) {
        int new_cap = fr->cap ? fr->cap * 2 : 256;
        fr->items = xrealloc(fr->items, (size_t)new_cap * sizeof(AfoWorkItem));
        fr->cap = new_cap;
    }
    AfoWorkItem *it = &fr->items[fr->count++];
    it->b = *b;
    if (n_rem > 0) memcpy(it->rem, rem, (size_t)n_rem * sizeof(Cell));
    it->n_rem = n_rem;
    it->pos = pos;
    it->base_depth = base_depth;
    it->breaks = breaks;
    it->connected = connected;
    it->added = added;
    it->disc = disc;
    if (pos > fr->max_pos) fr->max_pos = pos;
}

/* Dedicated serial prefix expansion for 2sides/4sides.  Like side_dfs(), this
 * contains no completion-feasibility pruning.  Empty exact domains are emitted
 * as deferred steps, so frontier creation itself cannot reproduce the old
 * zero-task/four-piece failure. */
static void side_build_frontier(Board *b, FcState *fc, Cell *seq, int n_seq,
                                int pos, int base_depth, int connected_so_far,
                                int added_so_far, int emit_pos,
                                const SearchCtx *cx,
                                uint64_t *local_solutions, DfsStats *st,
                                MismatchResult *mres, AfoFrontier *fr) {
    if (!order_is_side_growth(cx->mode))
        fatal("internal error: side frontier called for order %s",
              order_name(cx->mode));
    if (cx->k_budget != 0 || cx->input_breaks != 0)
        fatal("internal error: side frontier requires an exact zero-break board");
    if (search_stop_requested(cx->live)) return;
    if (((++g_tls_nodes) & (NODE_TICK_BATCH - 1ULL)) == 0) {
        search_node_tick(cx);
        if (search_stop_requested(cx->live)) return;
    }

    if (pos > 0 && (pos >= emit_pos || fr->count >= fr->target)) {
        afo_frontier_emit(fr, b, seq, n_seq, pos, base_depth,
                          0, connected_so_far, added_so_far, 0);
        return;
    }

    int depth = base_depth + pos;
    if (depth > MAX_SEQ_LEN)
        fatal("side frontier depth exceeds MAX_SEQ_LEN=%d", MAX_SEQ_LEN);

    if (cx->rstat) {
        int upper = cx->initial_n_placed + added_so_far + (n_seq - pos);
        int best_snapshot = atomic_load_explicit(&cx->rstat->best_total,
                                                 memory_order_relaxed);
        if (upper < best_snapshot) return;
    }

    st->visits[depth]++;
    if (depth > st->max_depth_entered) st->max_depth_entered = depth;

    if (pos == n_seq) {
        if (g_stop_active ? band_is_complete(b)
                          : board_count_placed(b) == NUM_PIECES) {
            if (!claim_complete_solution(cx->live)) return;
            st->completed_leaves++;
            (*local_solutions)++;
            write_solution(b, cx->config_id, cx->row);
            if (cx->collect) {
                int br = 0, pcs = 0;
                board_break_stats(b, &br, &pcs);
                mres_add(mres, b, br, pcs);
            }
        }
        return;
    }

    const int row = (int)seq[pos].row;
    const int col = (int)seq[pos].col;
    Candidate cand[MAX_CANDIDATES];
    int exact_count = 0;
    int n_cand = collect_candidates(b, fc, row, col, 0, false,
                                    cand, MAX_CANDIDATES, &exact_count,
                                    st, depth);
    if (n_cand != exact_count)
        fatal("internal error: side frontier generated mismatch candidates");

    uint64_t children = 0;
    for (int i = 0; i < n_cand && !search_stop_requested(cx->live); i++) {
        if (cand[i].breaks != 0)
            fatal("internal error: nonzero-break candidate in side frontier");

        const int adj = placed_neighbor_count(b, row, col);
        const int new_connected = connected_so_far + adj;
        dfs_place(b, fc, row, col, (int)cand[i].pid, (int)cand[i].spin);
        st->fit_ok[depth]++;
        if (depth + 1 > st->max_placed_attempted)
            st->max_placed_attempted = depth + 1;

        const int new_added = added_so_far + 1;
        const int n_total = cx->initial_n_placed + new_added;
        try_update_best(b, cx->initial_board, cx->initial_n_placed,
                        n_total, new_added, new_connected, 0,
                        row, col, cx->config_id, cx->row, cx->rstat, true);

        st->recursed[depth]++;
        children++;
        side_build_frontier(b, fc, seq, n_seq, pos + 1, base_depth,
                            new_connected, new_added, emit_pos, cx,
                            local_solutions, st, mres, fr);
        dfs_unplace(b, fc, row, col);
    }

    if (children == 0 && !search_stop_requested(cx->live)) {
        stats_note_dead(st, depth, row, col);
        side_build_frontier(b, fc, seq, n_seq, pos + 1, base_depth,
                            connected_so_far, added_so_far, emit_pos, cx,
                            local_solutions, st, mres, fr);
    }
}

/*
 * Serial prefix expansion used only by search-parallel mode.  It mirrors tail_dfs()
 * for MRV selection, mismatch policy, feasibility accounting, and skip-on-zero-
 * candidate behavior.  A frontier item stores rem[] and pos so workers resume
 * exactly the same subtree; skipped cells are not reconstructed from the Board.
 * emit_pos is the depth at which subtrees are handed to the frontier, so the
 * adaptive refinement loop can expand an existing item exactly one more level.
 */
static void afo_build_frontier(Board *b, FcState *fc, Cell *rem, int n_rem, int pos,
                               int base_depth, int breaks_so_far, int connected_so_far,
                               int added_so_far, int disc_used, int emit_pos,
                               const SearchCtx *cx, uint64_t *local_solutions,
                               DfsStats *st, MismatchResult *mres, AfoFrontier *fr) {
    if (order_is_side_growth(cx->mode))
        fatal("internal error: side-growth order entered generic frontier builder");
    const bool soft_completion = g_jump;
    if (search_stop_requested(cx->live)) return;
    if (((++g_tls_nodes) & (NODE_TICK_BATCH - 1ULL)) == 0) {
        search_node_tick(cx);
        if (search_stop_requested(cx->live)) return;
    }

    if (pos > 0 && (pos >= emit_pos || fr->count >= fr->target)) {
        afo_frontier_emit(fr, b, rem, n_rem, pos, base_depth,
                          breaks_so_far, connected_so_far, added_so_far, disc_used);
        return;
    }

    int depth = base_depth + pos;
    if (depth > MAX_SEQ_LEN) fatal("DFS depth exceeds MAX_SEQ_LEN=%d", MAX_SEQ_LEN);

    if (cx->rstat) {
        int upper = cx->initial_n_placed + added_so_far + (n_rem - pos);
        int best_snapshot = atomic_load_explicit(&cx->rstat->best_total, memory_order_relaxed);
        if (upper < best_snapshot) return;
    }

    st->visits[depth]++;
    if (depth > st->max_depth_entered) st->max_depth_entered = depth;

    /* The leaf: the end of the sequence, or the --early_release gate before it.
     * A released board needs no completeness test -- --jump is refused with the
     * option, so every position before the gate holds a placed piece. */
    if (pos == search_gate(n_rem, cx->release)) {
        if (release_on() ||
            (g_stop_active ? band_is_complete(b)
                           : board_count_placed(b) == NUM_PIECES)) {
            if (!claim_complete_solution(cx->live)) return;
            st->completed_leaves++;
            (*local_solutions)++;
            write_solution(b, cx->config_id, cx->row);
            if (cx->collect) {
                int br = 0, pcs = 0;
                board_break_stats(b, &br, &pcs);
                mres_add(mres, b, br, pcs);
            }
        }
        return;
    }

    int remaining_budget = cx->k_budget - breaks_so_far;
    if (remaining_budget < 0) return;

    const bool closing = cx->closing && n_rem - pos <= CC_MAX;
    int sel = closing && g_break_mode == BREAK_ANY && cx->mode == ORD_MRV
            ? closing_pick(b, rem, n_rem, pos, remaining_budget)
            : pick_next_cell(b, fc, rem, n_rem, pos, cx->mode, remaining_budget,
                             cx->layer);
    if (sel < 0) {
        stats_note_dead(st, depth, -1, -1);
        return;
    }
    if (sel != pos) { Cell t = rem[pos]; rem[pos] = rem[sel]; rem[sel] = t; }

    int row = (int)rem[pos].row;
    int col = (int)rem[pos].col;
    Candidate cand[MAX_CANDIDATES];
    int exact_count = 0;
    bool want_breaks_if_exact =
        (g_break_mode == BREAK_ANY) ||
        (g_break_mode == BREAK_LDS && disc_used < cx->lds_D);
    int n_cand = collect_candidates(b, fc, row, col, remaining_budget,
                                    want_breaks_if_exact,
                                    cand, MAX_CANDIDATES, &exact_count, st, depth);
    if (closing)
        n_cand = closing_filter(n_rem - pos, row, col, remaining_budget, cand, n_cand);

    int required_break = -1;
    if (g_break_mode == BREAK_STUCK) {
        if (exact_count > 0) {
            required_break = 0;
        } else {
            for (int i = 0; i < n_cand; i++) {
                if (cand[i].breaks > 0) { required_break = cand[i].breaks; break; }
            }
        }
    }

    uint64_t children = 0;
    for (int i = 0; i < n_cand && !search_stop_requested(cx->live); i++) {
        if ((int)cand[i].breaks > remaining_budget) continue;
        int new_disc = disc_used;
        if (g_break_mode == BREAK_STUCK) {
            if ((int)cand[i].breaks != required_break) continue;
        } else if (g_break_mode == BREAK_LDS &&
                   cand[i].breaks > 0 && exact_count > 0) {
            if (disc_used >= cx->lds_D) break;
            new_disc = disc_used + 1;
        }

        int adj = placed_neighbor_count(b, row, col);
        int new_breaks = breaks_so_far + (int)cand[i].breaks;
        int new_connected = connected_so_far + adj - (int)cand[i].breaks;
        dfs_place(b, fc, row, col, (int)cand[i].pid, (int)cand[i].spin);
        st->fit_ok[depth]++;
        if (depth + 1 > st->max_placed_attempted) st->max_placed_attempted = depth + 1;

        int new_added = added_so_far + 1;
        int n_total = cx->initial_n_placed + new_added;
        bool viable = true;
        if (!soft_completion) {
            if (fc->zero_domains > cx->k_budget - new_breaks) {
                st->fc_rejects[depth]++;
                viable = false;
            }
            if (viable && cx->closing &&
                !closing_child(b, rem + pos + 1, n_rem - pos - 1, row, col,
                               (int)cand[i].pid, cx->k_budget - new_breaks)) {
                st->closing_rejects[depth]++;
                viable = false;
            }
            /* The deficit moves only near the frame, the budget only on a
             * break; the record root (and k_start) covers the rest. */
            if (viable && g_edge_supply &&
                (cand[i].breaks > 0 || near_frame_cell(row, col)) &&
                edge_supply_deficit(b) > cx->k_budget - new_breaks) {
                st->edge_rejects[depth]++;
                viable = false;
            }
            if (viable && g_colour_count) {
                FeasIssue issue;
                if (!remaining_feasibility_ex(b, fc, &issue,
                                              cx->k_budget - new_breaks)) {
                    st->parity_rejects[depth]++;
                    viable = false;
                }
            }
            int n_left = n_rem - pos - 1;
            if (viable && hall_should_run(fc, rem + pos + 1, depth + 1, n_left)) {
                st->hall_calls[depth]++;
                if (hall_prune(fc, rem + pos + 1, n_left,
                               cx->k_budget - new_breaks, NULL)) {
                    st->hall_rejects[depth]++;
                    viable = false;
                }
            }
        }

        if (viable || soft_completion) {
            try_update_best(b, cx->initial_board, cx->initial_n_placed,
                            n_total, new_added, new_connected, new_breaks,
                            row, col, cx->config_id, cx->row, cx->rstat,
                            cx->k_budget == 0);
            st->recursed[depth]++;
            children++;
            afo_build_frontier(b, fc, rem, n_rem, pos + 1,
                               base_depth, new_breaks, new_connected, new_added,
                               new_disc, emit_pos, cx, local_solutions, st, mres, fr);
        }
        dfs_unplace(b, fc, row, col);
    }

    if (children == 0 && !search_stop_requested(cx->live)) {
        stats_note_dead(st, depth, row, col);
        if (soft_completion) {
            afo_build_frontier(b, fc, rem, n_rem, pos + 1,
                               base_depth, breaks_so_far, connected_so_far,
                               added_so_far, disc_used, emit_pos,
                               cx, local_solutions, st, mres, fr);
        }
    }

    if (sel != pos) { Cell t = rem[pos]; rem[pos] = rem[sel]; rem[sel] = t; }
}

static void run_search_at_k_search_parallel(Board *base, const SearchCtx *cx,
                                        uint64_t *local_solutions,
                                        DfsStats *stats, MismatchResult *mres) {
    const bool side_search = order_is_side_growth(cx->mode);
    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    if (nt <= 1) {
        Cell rem[MAX_SEQ_LEN]; int n_rem = 0;
        build_search_sequence_ordered(base, rem, &n_rem, cx->mode);
        FcState fc;
        fc_init(&fc, base);
        if (cx->closing) closing_root(base, rem, n_rem);
        if (side_search) {
            side_dfs(base, &fc, rem, n_rem, 0, 0,
                     cx->initial_connected, 0, cx,
                     local_solutions, stats, mres);
        } else {
            tail_dfs(base, &fc, rem, n_rem, 0, 0, cx->input_breaks,
                     cx->initial_connected, 0, 0, cx,
                     local_solutions, stats, mres);
        }
        return;
    }

    Cell rem[MAX_SEQ_LEN]; int n_rem = 0;
    build_search_sequence_ordered(base, rem, &n_rem, cx->mode);

    /* Overdecomposition.  Subtree sizes in a backtracking search differ by orders
     * of magnitude, so with only a few tasks per worker one oversized task decides
     * the wall time while everyone else waits at the barrier.  Building many small
     * tasks instead lets schedule(dynamic,1) even the load out on its own.  This
     * changes only the granularity of the work, never which subtrees are visited -
     * the exhaustive modes stay exhaustive. */
    long long target_ll = (long long)nt * (long long)SPLIT_TASKS_PER_THREAD;
    if (target_ll < nt) target_ll = nt;
    if (target_ll > INT_MAX) target_ll = INT_MAX;

    AfoFrontier fr;
    afo_frontier_init(&fr, (int)target_ll);

    /* Initial expansion to SPLIT_DEPTH. */
    uint64_t prefix_solutions = 0;
    {
        Board prefix = *base;
        FcState pfc;
        fc_init(&pfc, &prefix);
        if (cx->closing) closing_root(&prefix, rem, n_rem);
        if (side_search) {
            side_build_frontier(&prefix, &pfc, rem, n_rem, 0, 0,
                                cx->initial_connected, 0,
                                SPLIT_DEPTH, cx, &prefix_solutions,
                                stats, mres, &fr);
        } else {
            afo_build_frontier(&prefix, &pfc, rem, n_rem, 0, 0,
                               cx->input_breaks, cx->initial_connected, 0, 0,
                               SPLIT_DEPTH, cx, &prefix_solutions,
                               stats, mres, &fr);
        }
    }

    /* Adaptive refinement: with low branching near the root a fixed split
     * depth yields far fewer tasks than threads and starves large machines.
     * While below the task target, consume the SHALLOWEST frontier item and
     * expand it exactly one more level.  Each subtree is expanded at most once
     * (items are consumed), so no node is re-walked and no solution or best-
     * partial update is ever emitted twice. */
    int refine_depth = fr.max_pos;
    {
        /* Never refine past the leaf, which --early_release moves before the
         * end of the sequence; an item already at the gate is a leaf. */
        int depth_cap = search_gate(n_rem, cx->release) - 1;
        long long max_exp_ll = 16LL * (long long)fr.target;
        int max_expansions = (max_exp_ll > INT_MAX) ? INT_MAX : (int)max_exp_ll;
        int expansions = 0;
        while (fr.count > 0 && fr.count < fr.target &&
               expansions < max_expansions && !search_stop_requested(cx->live)) {
            int pick = -1;
            for (int i = 0; i < fr.count; i++) {
                const AfoWorkItem *it = &fr.items[i];
                if (it->pos >= search_gate(it->n_rem, cx->release) || it->pos >= depth_cap) continue;
                if (pick < 0 || it->pos < fr.items[pick].pos) pick = i;
            }
            if (pick < 0) break;                      /* nothing refinable left */
            AfoWorkItem item = fr.items[pick];        /* consume the item */
            fr.items[pick] = fr.items[--fr.count];
            FcState ifc;
            fc_init(&ifc, &item.b);
            if (cx->closing) closing_root(&item.b, item.rem + item.pos, item.n_rem - item.pos);
            if (side_search) {
                side_build_frontier(&item.b, &ifc, item.rem, item.n_rem,
                                    item.pos, item.base_depth, item.connected,
                                    item.added, item.pos + 1, cx,
                                    &prefix_solutions, stats, mres, &fr);
            } else {
                afo_build_frontier(&item.b, &ifc, item.rem, item.n_rem,
                                   item.pos, item.base_depth, item.breaks,
                                   item.connected, item.added, item.disc,
                                   item.pos + 1, cx, &prefix_solutions,
                                   stats, mres, &fr);
            }
            expansions++;
            if (item.pos + 1 > refine_depth) refine_depth = item.pos + 1;
        }
    }
    *local_solutions += prefix_solutions;

    if (g_verbose || fr.count < nt) {
        #pragma omp critical(stdout_print)
        {
            printf("[%s] search_parallel k=%d frontier_tasks=%d target=%d "
                   "split_depth=%d refined_to=%d\n",
                   cx->tag, cx->k_budget, fr.count, fr.target,
                   SPLIT_DEPTH, refine_depth);
            fflush(stdout);
        }
    }

    if (fr.count == 0 || search_stop_requested(cx->live)) {
        afo_frontier_free(&fr);
        return;
    }

    uint64_t worker_solutions = 0;
    #pragma omp parallel num_threads(nt) reduction(+:worker_solutions)
    {
        DfsStats thread_stats;
        stats_init(&thread_stats);

        /* Complete mismatch boards are collected per worker and merged after
         * the dynamic work loop.  Workers never mutate the shared MismatchResult
         * during DFS, so search-parallel mode has no collector data race. */
        MismatchResult thread_mres = {0};
        if (cx->collect) mres_init(&thread_mres);

        #pragma omp for schedule(dynamic,1)
        for (int wi = 0; wi < fr.count; wi++) {
            if (search_stop_requested(cx->live)) continue;
            const AfoWorkItem *it = &fr.items[wi];
            Board b = it->b;
            FcState wfc;
            fc_init(&wfc, &b);
            Cell local_rem[MAX_SEQ_LEN];
            if (it->n_rem > 0) memcpy(local_rem, it->rem, (size_t)it->n_rem * sizeof(Cell));
            if (cx->closing) closing_root(&b, local_rem + it->pos, it->n_rem - it->pos);
            uint64_t ls = 0;
            DfsStats lst;
            stats_init(&lst);
            if (side_search) {
                side_dfs(&b, &wfc, local_rem, it->n_rem, it->pos,
                         it->base_depth, it->connected, it->added, cx,
                         &ls, &lst, cx->collect ? &thread_mres : mres);
            } else {
                tail_dfs(&b, &wfc, local_rem, it->n_rem, it->pos,
                         it->base_depth, it->breaks, it->connected,
                         it->added, it->disc, cx,
                         &ls, &lst, cx->collect ? &thread_mres : mres);
            }
            worker_solutions += ls;
            stats_merge(&thread_stats, &lst);
        }

        #pragma omp critical(afo_stats_merge)
        { stats_merge(stats, &thread_stats); }

        if (cx->collect) {
            #pragma omp critical(afo_mres_merge)
            { mres_merge(mres, &thread_mres); }
            mres_free(&thread_mres);
        }
    }

    *local_solutions += worker_solutions;
    afo_frontier_free(&fr);
}

/* -- Search dispatch for one budget level k ----------------------------------- */

static void run_search_at_k(Board *base, const SearchCtx *cx,
                            uint64_t *local_solutions, DfsStats *stats,
                            MismatchResult *mres) {
    /* E555 makes the side-growth contract an executable invariant, not merely
     * an option convention.  These modes must never enter mismatch search or
     * any completion-only Hall/FC/color pruning path. */
    if (order_is_side_growth(cx->mode)) {
        if (g_jump || g_hall_mode != HALL_OFF || cx->k_budget != 0 ||
            cx->input_breaks != 0 || g_max_mismatch != 0)
            fatal("internal error: %s side-growth invariants violated",
                  order_name(cx->mode));
    }

    /* A resume cursor follows ONE serial DFS; main() refuses everything else. */
    if (cx->resume && (g_search_parallel || order_is_side_growth(cx->mode)))
        fatal("internal error: --resume reached a search-parallel or side-growth search");

    if (g_search_parallel) {
        run_search_at_k_search_parallel(base, cx, local_solutions, stats, mres);
        return;
    }

    Cell rem[MAX_SEQ_LEN]; int n_rem = 0;
    build_search_sequence_ordered(base, rem, &n_rem, cx->mode);
    FcState fc;
    fc_init(&fc, base);
    if (cx->closing) closing_root(base, rem, n_rem);
    if (order_is_side_growth(cx->mode)) {
        side_dfs(base, &fc, rem, n_rem, 0, 0,
                 cx->initial_connected, 0, cx,
                 local_solutions, stats, mres);
    } else {
        tail_dfs(base, &fc, rem, n_rem, 0, 0, cx->input_breaks,
                 cx->initial_connected, 0, 0, cx,
                 local_solutions, stats, mres);
    }
}

/* -- Ratchet (--break_mode ratchet) ------------------------------------------- *
 *
 * Exact search between breaks, each break committed where it got stuck:
 *   1. The exact search of --order from the base, on one thread, until
 *      exhausted or --ratchet_nodes; its deepest board is the new base.
 *   2. The stuck cell: the cell --order fills next (mrv/frontier: a cell with
 *      no exact fit first; 2sides/4sides: the first dead cell of the outermost
 *      open layer, the frame last under --frame_last).
 *   3. Every candidate there, cheapest break first, that passes tail_dfs's
 *      completion cuts gets its own exact search as in 1.
 *   4. The winner is the next base: with --ratchet_rollouts, the fewest breaks
 *      its dives completed with, then the deepest; else the deepest.  Ties go
 *      to the earlier (cheaper) candidate.  Repeat until complete, out of
 *      breaks, no candidate passes, or --time_limit.
 * Breaks count in edges.  The searches place exact fits only but cut with the
 * whole remaining budget, so no committed base is provably beyond --breaks.
 * Node caps, board-seeded dives and the candidate-order commit make the output
 * independent of the thread count; --time_limit only ends the run.  A record
 * with the machine to itself shares a step's candidates out among the threads.
 */

typedef struct {
    Board board;                     /* the search's best board */
    int   total, connected, broken, break_pieces, row, col;
    /* --ratchet_rollouts: the fewest total breaks the dives from `board`
     * completed with (INT_MAX: none ran), how many ran, and the best of them
     * when it is within --breaks (done_ok), a finished board in its own right. */
    int   rollout, dives;
    bool  done_ok;
    Board done;
} RatchetBest;

typedef struct {
    int         steps;               /* stuck cells broken through */
    long long   searches;            /* exact searches run */
    long long   dives;               /* rollout dives run */
    int         stuck_row, stuck_col;/* the last stuck cell; -1 = none */
    const char *ended;               /* why the ratchet stopped */
} RatchetReport;

/* Steps 1 and 3: the exact search from `start` (search frame), serial and
 * capped at g_ratchet_nodes nodes.  Its best board goes to *out; complete
 * boards to mres, as any search's.  (row,col) is the cell the candidate took,
 * the board's last piece until the search places one; -1 for step 1. */
static void ratchet_search(const Board *start, const SearchCtx *proto, RatchetBest *out,
                           int row, int col,
                           uint64_t *solutions, DfsStats *st, MismatchResult *mres) {
    Board b = *start;
    int conn = 0, brk = 0, bp = 0;
    board_edge_counts(&b, &conn, &brk);
    if (brk > 0) board_break_stats(&b, NULL, &bp);
    const int placed = board_count_placed(&b);

    out->board = b;
    RecStat prs;
    atomic_init(&prs.best_total, placed);
    prs.best_connected    = conn;
    prs.best_broken       = brk;
    prs.best_break_pieces = bp;
    prs.deepest_row = row;
    prs.deepest_col = col;
    prs.best_board  = &out->board;
    prs.ckpt_next   = HUGE_VAL;       /* the record checkpoints, not each search */
    prs.ckpt_dirty  = false;

    SearchLive live;
    search_live_init(&live);
    unsigned long long nodes = 0;
    SearchCtx cx = *proto;
    cx.initial_n_placed  = placed;
    cx.initial_connected = conn;
    cx.input_breaks      = brk;
    cx.rstat             = &prs;
    cx.live              = &live;
    cx.node_count        = g_ratchet_nodes > 0 ? &nodes : NULL;
    cx.node_cap          = g_ratchet_nodes;
    cx.exact_only        = true;

    Cell rem[MAX_SEQ_LEN]; int n_rem = 0;
    build_search_sequence_ordered(&b, rem, &n_rem, cx.mode);
    FcState fc;
    fc_init(&fc, &b);
    if (order_is_side_growth(cx.mode))
        side_dfs(&b, &fc, rem, n_rem, 0, 0, conn, 0, &cx, solutions, st, mres);
    else
        tail_dfs(&b, &fc, rem, n_rem, 0, 0, brk, conn, 0, 0, &cx, solutions, st, mres);

    out->total        = atomic_load_explicit(&prs.best_total, memory_order_relaxed);
    out->connected    = prs.best_connected;
    out->broken       = prs.best_broken;
    out->break_pieces = prs.best_break_pieces;
    out->row          = prs.deepest_row;
    out->col          = prs.deepest_col;
}

static bool ratchet_out_of_time(double deadline) {
    return g_stop || (deadline > 0.0 && omp_get_wtime() > deadline);
}

/* --ratchet_rollouts R: R greedy dives -- the stuck engine, lcv_pick()
 * included -- from the board a candidate's search reached.  Every dive fills
 * the board, so the score is the fewest total breaks a completion took: what
 * the commit leaves to finish, which depth alone does not see (it fills the
 * easy cells first and leaves the frame's neighbours for when the budget is
 * gone).  The dives are seeded from the board, not the clock, so the score is
 * the same on every run and at any thread count. */
static void ratchet_rollout(RatchetBest *x, int step, int ceiling, double deadline) {
    x->rollout = INT_MAX;
    x->dives   = 0;
    x->done_ok = false;
    const Board *b0 = &x->board;
    if (board_count_placed(b0) == NUM_PIECES) { x->rollout = x->broken; return; }

    Cell cells[MAX_SEQ_LEN]; int n = 0;
    build_search_sequence_ordered(b0, cells, &n, g_order_mode);
    FcState proto;
    fc_init(&proto, b0);
    const uint64_t master = splitmix64(board_state_hash(b0));
    Board b;
    FcState fc;
    for (int d = 0; d < g_ratchet_rollouts; d++) {
        if (ratchet_out_of_time(deadline)) break;
        RNG rng = rng_for(master, (uint64_t)step, (uint64_t)d);
        b  = *b0;
        fc = proto;
        greedy_dive(&b, &fc, cells, n, &rng);
        if (board_count_placed(&b) != NUM_PIECES)
            fatal("internal error: a ratchet rollout left %d cells empty",
                  NUM_PIECES - board_count_placed(&b));
        x->dives++;
        int brk = 0;
        board_break_stats(&b, &brk, NULL);
        if (brk < x->rollout) {
            x->rollout = brk;
            if (brk <= ceiling) { x->done = b; x->done_ok = true; }
        }
    }
}

/* A side-growth layer: the inset of build_side_sequence() holding (r,c). */
static int side_layer(int r, int c) {
    int d = c < PUZZLE_SIDE - 1 - c ? c : PUZZLE_SIDE - 1 - c;
    if (g_order_mode == ORD_4SIDES) {
        int dr = r < PUZZLE_SIDE - 1 - r ? r : PUZZLE_SIDE - 1 - r;
        if (dr < d) d = dr;
    }
    return d;
}

/* Step 2: the index in rem of the cell the base is stuck at. */
static int ratchet_stuck_cell(const Board *b, const FcState *fc, const Cell *rem, int n_rem,
                              int left, const int8_t (*layer)[PUZZLE_SIDE]) {
    if (!order_is_side_growth(g_order_mode))
        return pick_next_cell(b, fc, rem, n_rem, 0, g_order_mode, left, layer);
    /* --frame_last: the frame waits while any inner cell is open. */
    bool inner_open = false;
    if (g_frame_last)
        for (int j = 0; j < n_rem && !inner_open; j++)
            inner_open = !is_frame_cell(rem[j].row, rem[j].col);
    int lo = INT_MAX, first = -1;
    for (int j = 0; j < n_rem; j++) {
        if (inner_open && is_frame_cell(rem[j].row, rem[j].col)) continue;
        int l = side_layer(rem[j].row, rem[j].col);
        if (l < lo) lo = l;
    }
    for (int j = 0; j < n_rem; j++) {
        if (inner_open && is_frame_cell(rem[j].row, rem[j].col)) continue;
        if (side_layer(rem[j].row, rem[j].col) != lo) continue;
        if (fc_exact_count(fc, rem[j].row, rem[j].col) == 0) return j;
        if (first < 0) first = j;
    }
    return first;
}

/* Step 3's filter: tail_dfs's completion cuts on the base plus candidate c at
 * rem[at], with `left` breaks to spare after it.  Side growth runs no cuts.
 * The board and fc are restored. */
static bool ratchet_viable(Board *b, FcState *fc, const Cell *rem, int n_rem, int at,
                           const Candidate *c, int left) {
    if (order_uses_soft_completion(g_order_mode)) return true;
    const int r = rem[at].row, col = rem[at].col;
    dfs_place(b, fc, r, col, (int)c->pid, (int)c->spin);
    bool ok = fc->zero_domains <= left;
    if (ok && g_edge_supply) ok = edge_supply_deficit(b) <= left;
    if (ok && g_colour_count) {
        FeasIssue issue;
        ok = remaining_feasibility_ex(b, fc, &issue, left);
    }
    if (ok) {
        Cell open[MAX_SEQ_LEN]; int n = 0;
        for (int j = 0; j < n_rem; j++) if (j != at) open[n++] = rem[j];
        if (hall_should_run(fc, open, board_count_placed(b), n))
            ok = !hall_prune(fc, open, n, left, NULL);
    }
    dfs_unplace(b, fc, r, col);
    return ok;
}

/* The record's running best, as in try_update_best() but without the --best_n
 * tracks: every board a search reaches was offered to those already. */
static void ratchet_offer(RecStat *rs, const RatchetBest *x, const char *config_id_str) {
    bool  do_ckpt = false;
    Board ckpt_copy;
    omp_set_lock(&g_best_lock);
    if (partial_better(x->total, x->connected, x->broken, x->break_pieces,
                       atomic_load_explicit(&rs->best_total, memory_order_relaxed),
                       rs->best_connected, rs->best_broken, rs->best_break_pieces)) {
        rs->best_connected    = x->connected;
        rs->best_broken       = x->broken;
        rs->best_break_pieces = x->break_pieces;
        rs->deepest_row       = x->row;
        rs->deepest_col       = x->col;
        if (rs->best_board) *rs->best_board = x->board;
        atomic_store_explicit(&rs->best_total, x->total, memory_order_relaxed);
        if (g_ckpt_csv) {
            double now = omp_get_wtime();
            if (now >= rs->ckpt_next) {
                rs->ckpt_next  = now + CKPT_MIN_INTERVAL_SEC;
                rs->ckpt_dirty = false;
                ckpt_copy = x->board;
                do_ckpt = true;
            } else {
                rs->ckpt_dirty = true;
            }
        }
    }
    omp_unset_lock(&g_best_lock);
    if (do_ckpt) write_checkpoint_line(&ckpt_copy, config_id_str);
}

/* The ratchet over one record.  proto carries the record's search settings
 * (k_budget = the break ceiling, deadline, collect, layer); rstat, live, mres,
 * stats and solutions are the record's, as run_search_at_k() fills them.  A
 * step's candidates are shared out among nt threads.  --holes auto runs it on
 * one hole with its own rstat and live, and sets proto's rec_live/rec_rstat to
 * the record's for the heartbeat. */
static void run_ratchet(const Board *start, const SearchCtx *proto, RecStat *rstat,
                        SearchLive *live, uint64_t *local_solutions, DfsStats *stats,
                        MismatchResult *mres, RatchetReport *rep, int nt) {
    SearchCtx cx = *proto;
    if (!cx.rec_live) {
        cx.rec_live  = live;
        cx.rec_rstat = rstat;
    }
    cx.step      = 0;
    rep->steps = 0;
    rep->searches = 1;
    rep->dives = 0;
    rep->stuck_row = rep->stuck_col = -1;
    rep->ended = "time limit";

    int cap = 64;
    RatchetBest *res = xmalloc((size_t)cap * sizeof(RatchetBest));
    Candidate *cand = xmalloc((size_t)MAX_CANDIDATES * sizeof(Candidate));
    Candidate *adm  = xmalloc((size_t)MAX_CANDIDATES * sizeof(Candidate));

    /* Step 1 from the record's board. */
    ratchet_search(start, &cx, &res[0], -1, -1, local_solutions, stats, mres);
    ratchet_offer(rstat, &res[0], cx.config_id);
    Board base = res[0].board;
    const double t0 = cx.record_start;

    for (;;) {
        if (board_count_placed(&base) == NUM_PIECES) { rep->ended = "complete"; break; }
        if (ratchet_out_of_time(cx.deadline)) {
            search_request_stop(live, STOP_TIMEOUT);
            break;
        }
        int conn = 0, brk = 0;
        board_edge_counts(&base, &conn, &brk);
        const int left = cx.k_budget - brk;
        if (left <= 0) { rep->ended = "budget spent"; break; }

        /* Step 2. */
        Cell rem[MAX_SEQ_LEN]; int n_rem = 0;
        build_search_sequence_ordered(&base, rem, &n_rem, cx.mode);
        FcState fc;
        fc_init(&fc, &base);
        const int at = n_rem > 0 ? ratchet_stuck_cell(&base, &fc, rem, n_rem, left, cx.layer) : -1;
        if (at < 0) { rep->ended = "no open cell"; break; }
        const int r = rem[at].row, c = rem[at].col;
        rep->stuck_row = r;
        rep->stuck_col = c;

        /* Step 3: the candidates, cheapest break class first. */
        int exact = 0;
        const int n_cand = collect_candidates(&base, &fc, r, c, left, true, cand,
                                              MAX_CANDIDATES, &exact, NULL, 0);
        int n_adm = 0;
        for (int i = 0; i < n_cand; i++)
            if ((int)cand[i].breaks <= left &&
                ratchet_viable(&base, &fc, rem, n_rem, at, &cand[i], left - (int)cand[i].breaks))
                adm[n_adm++] = cand[i];
        if (n_adm == 0) {
            rep->ended = n_cand > 0 ? "no candidate passes the cuts"
                                    : "no candidate within the breaks left";
            break;
        }
        if (n_adm > cap) {
            cap = n_adm;
            res = xrealloc(res, (size_t)cap * sizeof(RatchetBest));
        }

        cx.step = rep->steps;
        uint64_t sols = 0;
        #pragma omp parallel num_threads(nt) if (nt > 1) reduction(+:sols)
        {
            DfsStats tst;
            stats_init(&tst);
            MismatchResult tm = {0};
            mres_init(&tm);
            #pragma omp for schedule(dynamic,1)
            for (int i = 0; i < n_adm; i++) {
                if (ratchet_out_of_time(cx.deadline)) { res[i].total = -1; continue; }
                Board child = base;
                board_place(&child, r, c, (int)adm[i].pid, (int)adm[i].spin);
                ratchet_search(&child, &cx, &res[i], r, c, &sols, &tst, &tm);
                if (g_ratchet_rollouts > 0)
                    ratchet_rollout(&res[i], rep->steps, cx.k_budget, cx.deadline);
            }
            #pragma omp critical(ratchet_merge)
            { stats_merge(stats, &tst); mres_merge(mres, &tm); }
            mres_free(&tm);
        }
        *local_solutions += sols;
        rep->searches += n_adm;

        /* Step 4, in candidate order whatever the threads did: the deepest, or
         * with rollouts the fewest breaks to complete, then the deepest.  A
         * rollout completion within --breaks is a finished board of the record. */
        int win = -1;
        for (int i = 0; i < n_adm; i++) {
            if (res[i].total < 0) continue;
            ratchet_offer(rstat, &res[i], cx.config_id);
            if (g_ratchet_rollouts > 0) {
                rep->dives += res[i].dives;
                if (res[i].done_ok) {
                    RatchetBest *f = &res[i];
                    RatchetBest d;
                    d.board = f->done;
                    d.total = NUM_PIECES;
                    board_edge_counts(&d.board, &d.connected, &d.broken);
                    board_break_stats(&d.board, NULL, &d.break_pieces);
                    d.row = d.col = -1;
                    ratchet_offer(rstat, &d, cx.config_id);
                    mres_add(mres, &d.board, d.broken, d.break_pieces);
                    (*local_solutions)++;
                    #pragma omp atomic
                    g_total_solutions++;
                }
            }
            if (win < 0 ||
                (g_ratchet_rollouts > 0
                   ? (res[i].rollout < res[win].rollout ||
                      (res[i].rollout == res[win].rollout && res[i].total > res[win].total))
                   : res[i].total > res[win].total))
                win = i;
        }
        if (win < 0) {                    /* the time ran out before any search */
            search_request_stop(live, STOP_TIMEOUT);
            break;
        }
        base = res[win].board;
        rep->steps++;
        if (g_verbose && cx.hole == 0) {          /* not inside --holes auto */
            #pragma omp critical(stdout_print)
            {
                char rb[48] = "";
                if (g_ratchet_rollouts > 0 && res[win].rollout != INT_MAX)
                    snprintf(rb, sizeof(rb), "  rollout best=%d", res[win].rollout);
                printf("[%s] ratchet step %d: (r=%d,c=%d) %d of %d candidates searched; "
                       "+%d broken -> %d pieces, broken=%d%s  t=%.1fs\n",
                       cx.tag, rep->steps, r, c, n_adm, n_cand, (int)adm[win].breaks,
                       res[win].total, res[win].broken, rb, omp_get_wtime() - t0);
                fflush(stdout);
            }
        }
    }
    free(adm);
    free(cand);
    free(res);
}

/* -- Schedule (--break_mode schedule) ------------------------------------------ *
 *
 * The record engines' endgame (Blackwood's break indexes, Verhaard's slip
 * array): a depth-first search whose broken edges unlock one by one as the
 * tail fills.  Per record, with m open cells and K = --breaks minus the
 * input's breaks:
 *   - break j = 1..K unlocks once floor(spread * m * (j-1) / K) tail cells are
 *     placed (SC_SPREAD; E555_SCHED_SPREAD to try another);
 *   - E555_SCHED_ISOLATED=1 (a tuning knob) keeps breaks isolated: one per
 *     candidate, never against a cell that already carries one;
 *   - every completion lowers the ceiling to its breaks minus one and the
 *     search goes on (branch and bound), so the best board found is written;
 *   - restarts: SC_RESTARTS searches (--restarts), each capped at SC_NODES
 *     nodes; restart r > 0 shuffles every break class, seeded by the start
 *     board and r.  Each restart has its own ceiling, so they run in any
 *     order on any number of threads; the record keeps the best board, the
 *     earliest restart's on ties.
 * The completion cuts use the ceiling, not the breaks unlocked so far (a
 * forced break may still come later), so they stay sound.  Node caps make the
 * output independent of the thread count; --time_limit (unlimited by default
 * here) only ends the run.  Under --resume a record's restarts run on one
 * thread, and a stop records its restart, ceiling, nodes and path.
 */

typedef struct {
    RatchetBest best;               /* the restart's best board */
    int   cap;                      /* its ceiling at the end */
    unsigned long long nodes;       /* nodes spent, an earlier session's included */
    uint64_t completions;
    bool  capped;                   /* ended by its node cap */
    bool  stopped;                  /* ended by --time_limit or a signal */
} SchedRun;

typedef struct {
    int   restarts;                 /* restarts run in this session */
    int   best_restart, best_breaks;/* the fewest-break completion; -1 = none */
    uint64_t completions;
    unsigned long long nodes;       /* nodes this session */
    int   tail, k;                  /* m and K */
    char  unlock[160];              /* the unlock points, for the log */
} SchedReport;

/* The schedule's unlock table for a tail of n_open cells starting with
 * input_breaks breaks: unlock[t] = input_breaks + #{ j : off_j <= t }. */
static void schedule_unlock(int16_t *unlock, int n_open, int input_breaks,
                            char *txt, size_t txt_sz) {
    const int K = g_max_mismatch - input_breaks;
    size_t off = 0;
    if (txt_sz) txt[0] = '\0';
    for (int t = 0; t <= n_open; t++) unlock[t] = (int16_t)input_breaks;
    for (int j = 1; j <= K; j++) {
        long long at = ((long long)g_sched_spread_milli * n_open * (j - 1)) /
                       (1000LL * K);
        for (int t = (int)at; t <= n_open; t++) unlock[t]++;
        if (txt_sz && off + 8 < txt_sz) appendf(txt, txt_sz, &off, j > 1 ? ",%lld" : "%lld", at);
    }
}

/* One restart from `start`: serial, capped at g_sched_nodes nodes.  cap0 and
 * nodes0 resume a restart an earlier session stopped (else K and 0). */
static void schedule_search(const Board *start, const SearchCtx *proto, int r,
                            uint64_t start_hash, int cap0, unsigned long long nodes0,
                            ResumeCursor *rc, SchedRun *out,
                            uint64_t *solutions, DfsStats *st, MismatchResult *mres) {
    Board b = *start;
    int conn = 0, brk = 0, bp = 0;
    board_edge_counts(&b, &conn, &brk);
    if (brk > 0) board_break_stats(&b, NULL, &bp);
    const int placed = board_count_placed(&b);

    out->best.board = b;
    RecStat prs;
    atomic_init(&prs.best_total, placed);
    prs.best_connected    = conn;
    prs.best_broken       = brk;
    prs.best_break_pieces = bp;
    prs.deepest_row = prs.deepest_col = -1;
    prs.best_board  = &out->best.board;
    prs.ckpt_next   = HUGE_VAL;       /* the record checkpoints, not each restart */
    prs.ckpt_dirty  = false;

    SchedState *ss = xmalloc(sizeof(*ss));
    memset(ss, 0, sizeof(*ss));
    schedule_unlock(ss->unlock, NUM_PIECES - placed, brk, NULL, 0);
    ss->cap  = cap0;
    ss->seed = r == 0 ? 0 : (splitmix64(start_hash ^ ((uint64_t)r * 0xD1B54A32D192ED03ULL)) | 1);
    for (int rr = 0; rr < PUZZLE_SIDE; rr++)
        for (int cc = 0; cc < PUZZLE_SIDE; cc++) {
            const Oriented *o = &b.cell[rr][cc];
            if (o->piece_id == EMPTY_PIECE) continue;
            if (cc + 1 < PUZZLE_SIDE && b.cell[rr][cc + 1].piece_id != EMPTY_PIECE &&
                o->right != b.cell[rr][cc + 1].left) {
                ss->cell_brk[rr][cc]++; ss->cell_brk[rr][cc + 1]++;
            }
            if (rr + 1 < PUZZLE_SIDE && b.cell[rr + 1][cc].piece_id != EMPTY_PIECE &&
                o->top != b.cell[rr + 1][cc].bottom) {
                ss->cell_brk[rr][cc]++; ss->cell_brk[rr + 1][cc]++;
            }
        }

    SearchLive live;
    search_live_init(&live);
    unsigned long long nodes = nodes0;
    SearchCtx cx = *proto;
    cx.initial_n_placed  = placed;
    cx.initial_connected = conn;
    cx.input_breaks      = brk;
    cx.rstat             = &prs;
    cx.live              = &live;
    cx.node_count        = &nodes;
    cx.node_cap          = g_sched_nodes;
    cx.sched             = ss;
    cx.resume            = rc;
    cx.step              = r;
    cx.lds_D             = g_lds_max >= 0 ? g_lds_max : INT_MAX;

    Cell rem[MAX_SEQ_LEN]; int n_rem = 0;
    build_search_sequence_ordered(&b, rem, &n_rem, cx.mode);
    FcState fc;
    fc_init(&fc, &b);
    tail_dfs(&b, &fc, rem, n_rem, 0, 0, brk, conn, 0, 0, &cx, solutions, st, mres);

    out->best.total        = atomic_load_explicit(&prs.best_total, memory_order_relaxed);
    out->best.connected    = prs.best_connected;
    out->best.broken       = prs.best_broken;
    out->best.break_pieces = prs.best_break_pieces;
    out->best.row          = prs.deepest_row;
    out->best.col          = prs.deepest_col;
    out->cap         = ss->cap;
    out->nodes       = nodes;
    out->completions = ss->completions;
    out->capped      = nodes > g_sched_nodes;
    out->stopped     = !out->capped && search_stop_requested(&live);
    free(ss);
}

/* A finished (or stopped) restart joins the record, in restart order. */
static void schedule_merge(RecStat *rstat, const SchedRun *run, int r,
                           unsigned long long nodes0, const char *config_id,
                           SchedReport *rep) {
    ratchet_offer(rstat, &run->best, config_id);
    rep->restarts++;
    rep->nodes       += run->nodes - nodes0;
    rep->completions += run->completions;
    if (run->best.total == NUM_PIECES &&
        (rep->best_breaks < 0 || run->best.broken < rep->best_breaks)) {
        rep->best_breaks  = run->best.broken;
        rep->best_restart = r;
    }
}

static void run_schedule(const Board *start, const SearchCtx *proto, RecStat *rstat,
                         SearchLive *live, ResumeCursor *rcur, const ResumeId *rid,
                         uint64_t *local_solutions, DfsStats *stats,
                         MismatchResult *mres, SchedReport *rep, int nt) {
    SearchCtx cx = *proto;
    cx.rec_live  = live;
    cx.rec_rstat = rstat;
    const int R = g_sched_restarts, K = g_max_mismatch;
    const uint64_t start_hash = board_state_hash(start);
    int in_brk = 0, in_conn = 0;
    board_edge_counts(start, &in_conn, &in_brk);
    int16_t unlock[MAX_SEQ_LEN + 1];
    rep->tail = NUM_PIECES - board_count_placed(start);
    rep->k    = K - in_brk;
    schedule_unlock(unlock, rep->tail, in_brk, rep->unlock, sizeof(rep->unlock));
    rep->best_restart = rep->best_breaks = -1;
    const int r0 = (rid && rid->sched) ? rid->s_restart : 0;

    if (nt <= 1 || rcur) {
        int r = r0;
        for (; r < R; r++) {
            if (ratchet_out_of_time(cx.deadline)) break;
            if (rcur && r != r0) resume_cursor_init(rcur, NULL);
            const bool cont = rid && rid->sched && r == r0;
            const int cap0 = cont ? rid->s_cap : K;
            const unsigned long long n0 = cont ? rid->s_nodes : 0;
            SchedRun run;
            schedule_search(start, &cx, r, start_hash, cap0, n0, rcur, &run,
                            local_solutions, stats, mres);
            schedule_merge(rstat, &run, r, n0, cx.config_id, rep);
            if (rcur && rcur->mismatch) return;
            if (run.stopped) {
                search_request_stop(live, STOP_TIMEOUT);
                if (rcur) { rcur->s_restart = r; rcur->s_cap = run.cap; rcur->s_nodes = run.nodes; }
                return;
            }
        }
        if (r < R) {                    /* stopped between two restarts */
            search_request_stop(live, STOP_TIMEOUT);
            if (rcur) {
                resume_cursor_init(rcur, NULL);
                rcur->captured  = true; /* at= the root of restart r */
                rcur->s_restart = r;
                rcur->s_cap     = K;
                rcur->s_nodes   = 0;
            }
        }
        return;
    }

    SchedRun *runs = xmalloc((size_t)R * sizeof(SchedRun));
    for (int r = 0; r < R; r++) runs[r].best.total = -1;
    uint64_t sols = 0;
    #pragma omp parallel num_threads(nt) reduction(+:sols)
    {
        DfsStats tst;
        stats_init(&tst);
        MismatchResult tm = {0};
        mres_init(&tm);
        #pragma omp for schedule(dynamic,1)
        for (int r = 0; r < R; r++) {
            if (ratchet_out_of_time(cx.deadline)) continue;
            schedule_search(start, &cx, r, start_hash, K, 0, NULL, &runs[r], &sols,
                            &tst, &tm);
        }
        #pragma omp critical(schedule_merge)
        { stats_merge(stats, &tst); mres_merge(mres, &tm); }
        mres_free(&tm);
    }
    *local_solutions += sols;
    bool stopped = false;
    for (int r = 0; r < R; r++) {
        if (runs[r].best.total < 0) { stopped = true; continue; }
        schedule_merge(rstat, &runs[r], r, 0, cx.config_id, rep);
        stopped |= runs[r].stopped;
    }
    if (stopped) search_request_stop(live, STOP_TIMEOUT);
    free(runs);
}

/* -- Auto holes (--holes auto) ------------------------------------------------ *
 *
 * Repairs a complete board with B breaks, hole by hole:
 *   1. Units: broken junctions that share a cell, ordered by lowest cell.
 *   2. Plan: from each unit a subset grows by the nearest unit (Chebyshev
 *      distance between their cells, ties to the lower cell), up to
 *      HOLE_UNITS.  Each subset opens its break cells widened by a ring
 *      r = 0, 1, ... while the hole fits --hole_cells, plus up to HOLE_DONORS
 *      donors.  Smallest holes first, duplicates dropped.
 *   3. Each hole is lifted and refilled under the ceiling B-1, starting at
 *      that ceiling.  A hole touching at most HOLE_EXACT_BREAKS breaks gets
 *      the exhaustive search: each completion lowers the ceiling, and an
 *      exhausted level proves the hole cannot do better.  A larger one gets
 *      the ratchet, which proves nothing.  --break_mode lds/any/ratchet forces
 *      one engine.
 *   4. Holes go in batches of HOLE_BATCH; after a batch with a gain the best
 *      one is committed (fewest breaks, then plan order) and the plan rebuilt.
 *   5. Until a whole plan gains nothing, B = 0, or --time_limit.
 * A donor is a piece outside the hole that fits a hole cell with >= 2 locked
 * sides (facing the board edge or a cell outside the hole) on all of them:
 * one side lets dozens of pieces in, two a few.  Ranked by the cells it fits,
 * then the sides, then cells that already carry breaks, then cell index.
 * A hole's outcome depends only on its cells and their border (breaks add up,
 * so the hole keeps h-1 breaks to spare whatever B is), so it is cached by
 * that state and not searched again until it changes; a cached gain is
 * re-applied.  Serial node-capped searches, a fixed batch and the plan-order
 * commit keep the output independent of the thread count.
 */

typedef struct { uint64_t w[USED_WORDS]; } CellSet;
static inline void cs_add(CellSet *s, int i) { s->w[i >> 6] |= 1ULL << (i & 63); }
static inline bool cs_has(const CellSet *s, int i) { return (s->w[i >> 6] >> (i & 63)) & 1ULL; }
static inline int cs_count(const CellSet *s) {
    int n = 0;
    for (int w = 0; w < USED_WORDS; w++) n += __builtin_popcountll(s->w[w]);
    return n;
}
static int cs_list(const CellSet *s, int *out) {
    int n = 0;
    for (int i = 0; i < NUM_PIECES; i++) if (cs_has(s, i)) out[n++] = i;
    return n;
}

typedef struct {
    CellSet cells;            /* every cell lifted: the ring and the donors */
    int     n_cells, n_donors, ring, n_units;
    int     breaks;           /* broken junctions touching the hole */
    int     first, seq;       /* lowest cell; creation order (sort tie-break) */
} HoleSpec;

enum { HOLE_UNFINISHED = 0, HOLE_PROVED, HOLE_NOGAIN, HOLE_GAIN };

typedef struct {
    int   outcome;
    bool  proved;             /* the ceiling search finished: no better fill */
    bool  ratchet;            /* searched by the ratchet */
    bool  cached;             /* a cached gain, re-applied */
    int   breaks;             /* HOLE_GAIN: the board's breaks */
    Board board;              /* HOLE_GAIN: the board */
} HoleResult;

typedef struct {
    uint64_t key;
    int      outcome;
    Board   *gain;            /* HOLE_GAIN: the board it reached (hole cells used) */
} HoleCacheEntry;

typedef struct {
    int         planned, searched, better, proved, nogain, unfinished, gains, cached;
    int         removed;      /* breaks removed */
    const char *ended;
} HoleReport;

static inline bool hole_uses_ratchet(int breaks) {
    if (g_break_mode == BREAK_RATCHET) return true;
    if (g_break_mode_given) return false;          /* lds or any for every hole */
    return breaks > HOLE_EXACT_BREAKS;
}

static int uf_find(int *par, int x) {
    while (par[x] != x) x = par[x] = par[par[x]];
    return x;
}

/* Broken junctions per cell, and the units: the cells joined by broken
 * junctions, one set per connected group, in order of their lowest cell. */
static int hole_units(const Board *b, int nbreak[NUM_PIECES], CellSet *units) {
    int par[NUM_PIECES];
    for (int i = 0; i < NUM_PIECES; i++) { par[i] = i; nbreak[i] = 0; }
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const Oriented *o = &b->cell[r][c];
            if (o->piece_id == EMPTY_PIECE) continue;
            const int a = r * PUZZLE_SIDE + c;
            if (c + 1 < PUZZLE_SIDE && b->cell[r][c+1].piece_id != EMPTY_PIECE &&
                o->right != b->cell[r][c+1].left) {
                nbreak[a]++; nbreak[a+1]++;
                par[uf_find(par, a)] = uf_find(par, a + 1);
            }
            if (r + 1 < PUZZLE_SIDE && b->cell[r+1][c].piece_id != EMPTY_PIECE &&
                o->top != b->cell[r+1][c].bottom) {
                nbreak[a]++; nbreak[a+PUZZLE_SIDE]++;
                par[uf_find(par, a)] = uf_find(par, a + PUZZLE_SIDE);
            }
        }
    int id[NUM_PIECES], n = 0;
    for (int i = 0; i < NUM_PIECES; i++) id[i] = -1;
    for (int i = 0; i < NUM_PIECES; i++) {
        if (nbreak[i] == 0) continue;
        int root = uf_find(par, i);
        if (id[root] < 0) { id[root] = n; memset(&units[n], 0, sizeof(CellSet)); n++; }
        cs_add(&units[id[root]], i);
    }
    return n;
}

/* Chebyshev distance between two cell lists. */
static int cell_list_distance(const int *a, int na, const int *b, int nb) {
    int best = INT_MAX;
    for (int i = 0; i < na; i++)
        for (int j = 0; j < nb; j++) {
            int dr = abs(a[i] / PUZZLE_SIDE - b[j] / PUZZLE_SIDE);
            int dc = abs(a[i] % PUZZLE_SIDE - b[j] % PUZZLE_SIDE);
            int d = dr > dc ? dr : dc;
            if (d < best) best = d;
        }
    return best;
}

/* Broken junctions with at least one end in the hole. */
static int hole_breaks_touched(const Board *b, const CellSet *h) {
    int n = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const int a = r * PUZZLE_SIDE + c;
            const Oriented *o = &b->cell[r][c];
            if (c + 1 < PUZZLE_SIDE && (cs_has(h, a) || cs_has(h, a + 1)) &&
                o->right != b->cell[r][c+1].left) n++;
            if (r + 1 < PUZZLE_SIDE && (cs_has(h, a) || cs_has(h, a + PUZZLE_SIDE)) &&
                o->top != b->cell[r+1][c].bottom) n++;
        }
    return n;
}

typedef struct { int cell, fits, lock, damaged; } HoleDonor;

static int hole_donor_cmp(const void *pa, const void *pb) {
    const HoleDonor *a = pa, *b = pb;
    if (a->fits != b->fits) return b->fits - a->fits;
    if (a->lock != b->lock) return b->lock - a->lock;
    if (a->damaged != b->damaged) return b->damaged - a->damaged;
    return a->cell - b->cell;
}

/* Add up to max_d donors to the hole h (see the section comment); returns how
 * many.  `keep` marks cells never opened (the clues under --clue_*). */
static int hole_add_donors(const Board *b, CellSet *h, int max_d,
                           const int nbreak[NUM_PIECES], const CellSet *keep) {
    if (max_d <= 0) return 0;
    int tr[NUM_PIECES], tcol[NUM_PIECES], tlock[NUM_PIECES], need[NUM_PIECES][4];
    int nt = 0;
    for (int i = 0; i < NUM_PIECES; i++) {
        if (!cs_has(h, i)) continue;
        const int r = i / PUZZLE_SIDE, c = i % PUZZLE_SIDE;
        int nd[4], lock = 0;
        /* top, right, bottom, left: grey on the board edge, the neighbour's
         * facing colour when it stays, -1 when it is lifted too */
        nd[0] = r == PUZZLE_SIDE - 1 ? 0 : cs_has(h, i + PUZZLE_SIDE) ? -1 : b->cell[r+1][c].bottom;
        nd[1] = c == PUZZLE_SIDE - 1 ? 0 : cs_has(h, i + 1)           ? -1 : b->cell[r][c+1].left;
        nd[2] = r == 0               ? 0 : cs_has(h, i - PUZZLE_SIDE) ? -1 : b->cell[r-1][c].top;
        nd[3] = c == 0               ? 0 : cs_has(h, i - 1)           ? -1 : b->cell[r][c-1].right;
        for (int d = 0; d < 4; d++) if (nd[d] >= 0) lock++;
        if (lock < 2) continue;
        tr[nt] = r; tcol[nt] = c; tlock[nt] = lock;
        memcpy(need[nt], nd, sizeof(nd));
        nt++;
    }
    if (nt == 0) return 0;

    HoleDonor cand[NUM_PIECES];
    int nc = 0;
    for (int d = 0; d < NUM_PIECES; d++) {
        if (cs_has(h, d) || (keep && cs_has(keep, d))) continue;
        const int pid = b->cell[d / PUZZLE_SIDE][d % PUZZLE_SIDE].piece_id;
        if (pid < 0) continue;
        int fits = 0, lock = 0;
        for (int t = 0; t < nt; t++) {
            bool ok = false;
            for (int s = 0; s < 4 && !ok; s++) {
                if ((g_piece_spin_mask[pid] & (1u << s)) == 0) continue;
                const Oriented *o = &g_oriented[pid][s];
                if (!frame_zero_rule_ok(tr[t], tcol[t], o)) continue;
                ok = (need[t][0] < 0 || o->top    == need[t][0]) &&
                     (need[t][1] < 0 || o->right  == need[t][1]) &&
                     (need[t][2] < 0 || o->bottom == need[t][2]) &&
                     (need[t][3] < 0 || o->left   == need[t][3]);
            }
            if (ok) { fits++; if (tlock[t] > lock) lock = tlock[t]; }
        }
        if (fits > 0) {
            cand[nc].cell = d; cand[nc].fits = fits; cand[nc].lock = lock;
            cand[nc].damaged = nbreak[d] > 0;
            nc++;
        }
    }
    qsort(cand, (size_t)nc, sizeof(HoleDonor), hole_donor_cmp);
    if (nc > max_d) nc = max_d;
    for (int i = 0; i < nc; i++) cs_add(h, cand[i].cell);
    return nc;
}

static int hole_spec_cmp(const void *pa, const void *pb) {
    const HoleSpec *a = pa, *b = pb;
    if (a->n_cells != b->n_cells) return a->n_cells - b->n_cells;
    if (a->breaks  != b->breaks)  return a->breaks  - b->breaks;
    if (a->first   != b->first)   return a->first   - b->first;
    return a->seq - b->seq;
}

/* The plan for board b: up to max_plan holes, in search order. */
static int hole_plan(const Board *b, HoleSpec *plan, int max_plan, int *n_units_out,
                     bool *full) {
    int nbreak[NUM_PIECES];
    CellSet units[NUM_PIECES];
    const int nu = hole_units(b, nbreak, units);
    if (n_units_out) *n_units_out = nu;
    int (*ulist)[NUM_PIECES] = xmalloc((size_t)(nu > 0 ? nu : 1) * sizeof *ulist);
    int ulen[NUM_PIECES];
    for (int u = 0; u < nu; u++) ulen[u] = cs_list(&units[u], ulist[u]);

    CellSet keep;                       /* --clue_*: the clues stay */
    memset(&keep, 0, sizeof(keep));
    for (int i = 0; i < NUM_PIECES; i++)
        if (cell_holds_home_clue(b, i / PUZZLE_SIDE, i % PUZZLE_SIDE)) cs_add(&keep, i);

    int n = 0;
    for (int u = 0; u < nu && n < max_plan; u++) {
        bool in[NUM_PIECES] = { false };
        in[u] = true;
        CellSet core = units[u];
        int clist[NUM_PIECES], nclist = ulen[u];
        memcpy(clist, ulist[u], (size_t)ulen[u] * sizeof(int));
        for (int nun = 1; ; nun++) {
            for (int ring = 0; n < max_plan; ring++) {
                CellSet h;
                memset(&h, 0, sizeof(h));
                for (int k = 0; k < nclist; k++) {
                    const int r0 = clist[k] / PUZZLE_SIDE, c0 = clist[k] % PUZZLE_SIDE;
                    for (int r = r0 - ring; r <= r0 + ring; r++)
                        for (int c = c0 - ring; c <= c0 + ring; c++)
                            if (r >= 0 && r < PUZZLE_SIDE && c >= 0 && c < PUZZLE_SIDE &&
                                !cs_has(&keep, r * PUZZLE_SIDE + c))
                                cs_add(&h, r * PUZZLE_SIDE + c);
                }
                const int nc = cs_count(&h);
                if (nc > g_hole_cells) break;
                HoleSpec *hs = &plan[n];
                hs->n_donors = hole_add_donors(b, &h, HOLE_DONORS < g_hole_cells - nc
                                                      ? HOLE_DONORS : g_hole_cells - nc,
                                               nbreak, &keep);
                hs->cells   = h;
                hs->n_cells = cs_count(&h);
                hs->ring    = ring;
                hs->n_units = nun;
                hs->breaks  = hole_breaks_touched(b, &h);
                hs->first   = 0;
                while (hs->first < NUM_PIECES && !cs_has(&h, hs->first)) hs->first++;
                hs->seq     = n;
                bool dup = hs->breaks == 0;
                for (int k = 0; k < n && !dup; k++)
                    dup = memcmp(&plan[k].cells, &h, sizeof(CellSet)) == 0;
                if (!dup) n++;
                if (nc == NUM_PIECES) break;
            }
            if (nun >= HOLE_UNITS || cs_count(&core) > g_hole_cells) break;
            int v = -1, vd = INT_MAX;           /* the nearest unit not yet in */
            for (int w = 0; w < nu; w++) {
                if (in[w]) continue;
                int d = cell_list_distance(clist, nclist, ulist[w], ulen[w]);
                if (d < vd) { vd = d; v = w; }
            }
            if (v < 0) break;
            in[v] = true;
            for (int k = 0; k < ulen[v]; k++) { cs_add(&core, ulist[v][k]); clist[nclist++] = ulist[v][k]; }
        }
    }
    free(ulist);
    *full = n == max_plan;      /* the holes generated last were not planned */
    qsort(plan, (size_t)n, sizeof(HoleSpec), hole_spec_cmp);
    return n;
}

/* The cache key: the hole's cells and the cells bordering it, each with its
 * piece and spin -- everything a hole search depends on. */
static uint64_t hole_key(const Board *b, const CellSet *h) {
    uint64_t k = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < NUM_PIECES; i++) {
        const int r = i / PUZZLE_SIDE, c = i % PUZZLE_SIDE;
        const bool in = cs_has(h, i);
        if (!in && !((r + 1 < PUZZLE_SIDE && cs_has(h, i + PUZZLE_SIDE)) ||
                     (r > 0 && cs_has(h, i - PUZZLE_SIDE)) ||
                     (c + 1 < PUZZLE_SIDE && cs_has(h, i + 1)) ||
                     (c > 0 && cs_has(h, i - 1))))
            continue;
        const Oriented *o = &b->cell[r][c];
        uint64_t v = ((uint64_t)i << 32) | ((uint64_t)(uint16_t)o->piece_id << 8) |
                     (uint64_t)o->rotation | (in ? (1ULL << 40) : 0);
        k = splitmix64(k ^ v);
    }
    return k;
}

/* A private running best for one search, seeded with its start board; the
 * record checkpoints, not each search (ratchet_search() does the same). */
static void hole_rstat_init(RecStat *rs, Board *best, const Board *start) {
    int conn = 0, brk = 0, bp = 0;
    board_edge_counts(start, &conn, &brk);
    if (brk > 0) board_break_stats(start, NULL, &bp);
    *best = *start;
    atomic_init(&rs->best_total, board_count_placed(start));
    rs->best_connected    = conn;
    rs->best_broken       = brk;
    rs->best_break_pieces = bp;
    rs->deepest_row = rs->deepest_col = -1;
    rs->best_board  = best;
    rs->ckpt_next   = HUGE_VAL;
    rs->ckpt_dirty  = false;
}

/* Lift hole hs from the incumbent (B breaks) and refill it under the ceiling
 * B-1.  proto carries the record's settings and rec_live/rec_rstat. */
static void hole_search(const Board *inc, int B, const HoleSpec *hs, int idx,
                        const SearchCtx *proto, HoleResult *out) {
    out->outcome = HOLE_UNFINISHED;
    out->proved  = false;
    out->ratchet = hole_uses_ratchet(hs->breaks);
    out->cached  = false;
    out->breaks  = -1;

    Board b = *inc;
    for (int i = 0; i < NUM_PIECES; i++)
        if (cs_has(&hs->cells, i)) board_unplace(&b, i / PUZZLE_SIDE, i % PUZZLE_SIDE);
    int conn = 0, brk = 0;
    board_edge_counts(&b, &conn, &brk);
    const int ceiling = B - 1;
    const int allow   = ceiling - brk;            /* breaks the fill may take */
    if (allow < 0) { out->outcome = HOLE_PROVED; out->proved = true; return; }

    /* The record root's cuts on the lifted board: one past the ceiling proves
     * the hole without a search. */
    FcState fc;
    fc_init(&fc, &b);
    Cell seq[MAX_SEQ_LEN]; int n_seq = 0;
    build_search_sequence_ordered(&b, seq, &n_seq, proto->mode);
    int lb = 0;
    bool dead = fc.zero_domains > allow;
    if (!dead && g_colour_count) {
        FeasIssue issue;
        dead = !remaining_feasibility_ex(&b, &fc, &issue, allow);
    }
    if (!dead && g_edge_supply) {
        int d = edge_supply_deficit(&b);
        if (d > lb) lb = d;
        dead = d > allow;
    }
    if (!dead && g_hall_mode != HALL_OFF) {
        int def = 0;
        hall_prune(&fc, seq, n_seq, INT_MAX, &def);
        if (def > lb) lb = def;
        dead = def > allow;
    }
    if (!dead && g_closing_cut) {
        int d = closing_root(&b, seq, n_seq);
        if (d > lb) lb = d;
        dead = d > allow;
    }
    if (dead) { out->outcome = HOLE_PROVED; out->proved = true; return; }

    int8_t layer[PUZZLE_SIDE][PUZZLE_SIDE];
    if (proto->mode == ORD_FRONTIER) frontier_layers(&b, layer);
    SearchCtx cx = *proto;
    cx.initial_board     = &b;
    cx.initial_n_placed  = board_count_placed(&b);
    cx.initial_connected = conn;
    cx.input_breaks      = brk;
    cx.collect           = true;
    cx.release           = 0;
    cx.resume            = NULL;
    cx.hole              = idx + 1;
    cx.layer             = (const int8_t (*)[PUZZLE_SIDE])layer;
    cx.lds_D             = 0;

    RecStat prs;
    Board pbest;
    SearchLive plive;
    DfsStats *st = xmalloc(sizeof(DfsStats));
    stats_init(st);
    uint64_t sols = 0;

    if (out->ratchet) {
        cx.k_budget = ceiling;
        hole_rstat_init(&prs, &pbest, &b);
        search_live_init(&plive);
        MismatchResult m = {0};
        mres_init(&m);
        RatchetReport rr;
        memset(&rr, 0, sizeof(rr));
        run_ratchet(&b, &cx, &prs, &plive, &sols, st, &m, &rr, 1);
        if (m.found && m.items[0].breaks <= ceiling) {
            out->outcome = HOLE_GAIN;
            out->board   = m.items[0].board;
            out->breaks  = m.items[0].breaks;
        } else {
            out->outcome = (search_stop_reason(&plive) & STOP_TIMEOUT) ? HOLE_UNFINISHED
                                                                         : HOLE_NOGAIN;
        }
        mres_free(&m);
        free(st);
        return;
    }

    /* Exhaustive: from the ceiling down, each completion lowering it. */
    unsigned long long nodes = 0;
    const int lowest = brk + lb;
    cx.closing = g_closing_cut;
    bool stopped = false, capped = false;
    int k = ceiling;
    while (k >= lowest && !stopped) {
        const int full_d = g_break_mode == BREAK_ANY ? 0 : k - brk;
        int d_hi = full_d;
        if (g_break_mode != BREAK_ANY && g_lds_max >= 0 && g_lds_max < d_hi) d_hi = g_lds_max;
        bool found = false;
        for (int D = 0; D <= d_hi && !found && !stopped; D++) {
            hole_rstat_init(&prs, &pbest, &b);
            search_live_init(&plive);
            MismatchResult m = {0};
            mres_init(&m);
            cx.k_budget   = k;
            cx.lds_D      = D;
            cx.rstat      = &prs;
            cx.live       = &plive;
            cx.node_count = &nodes;
            cx.node_cap   = HOLE_NODES;
            if (cx.closing) closing_root(&b, seq, n_seq);
            Board w = b;
            FcState wf = fc;
            Cell rem[MAX_SEQ_LEN];
            memcpy(rem, seq, (size_t)n_seq * sizeof(Cell));
            tail_dfs(&w, &wf, rem, n_seq, 0, 0, brk, conn, 0, 0, &cx, &sols, st, &m);
            if (m.found) {
                found = true;
                out->outcome = HOLE_GAIN;
                out->board   = m.items[0].board;
                out->breaks  = m.items[0].breaks;
            } else if (search_stop_requested(&plive)) {
                stopped = true;
                capped  = nodes > HOLE_NODES;
            }
            mres_free(&m);
        }
        if (found) { k = out->breaks - 1; continue; }
        if (!stopped) {
            if (d_hi == full_d) out->proved = true;   /* the level is exhausted */
            else capped = true;                        /* --lds_max: not a proof */
        }
        break;
    }
    if (k < lowest) out->proved = true;
    if (out->outcome != HOLE_GAIN)
        out->outcome = out->proved ? HOLE_PROVED : capped ? HOLE_NOGAIN : HOLE_UNFINISHED;
    free(st);
}

/* The incumbent with hole cells taken from `from` (a cached gain). */
static void hole_apply(Board *dst, const Board *from, const CellSet *h) {
    for (int i = 0; i < NUM_PIECES; i++)
        if (cs_has(h, i)) board_unplace(dst, i / PUZZLE_SIDE, i % PUZZLE_SIDE);
    for (int i = 0; i < NUM_PIECES; i++) {
        if (!cs_has(h, i)) continue;
        const Oriented *o = &from->cell[i / PUZZLE_SIDE][i % PUZZLE_SIDE];
        board_place(dst, i / PUZZLE_SIDE, i % PUZZLE_SIDE, o->piece_id, o->rotation);
    }
}

/* --verbose: a hole on the board, search frame: '#' kept, 'x' a lifted break
 * cell, 'o' another lifted cell, 'd' a donor (lifted, apart from the ring). */
static void draw_hole_map(const char *tag, const Board *b, const HoleSpec *hs) {
    int nbreak[NUM_PIECES];
    CellSet units[NUM_PIECES];
    hole_units(b, nbreak, units);
    char buf[2048]; size_t off = 0;
    appendf(buf, sizeof(buf), &off, "[%s] hole map (top row first; '#' kept, 'x' break "
            "cell, 'o' ring, 'd' donor):\n", tag);
    for (int r = PUZZLE_SIDE - 1; r >= 0; r--) {
        appendf(buf, sizeof(buf), &off, "  %2d ", r);
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            const int i = r * PUZZLE_SIDE + c;
            char ch = '#';
            if (cs_has(&hs->cells, i)) {
                bool ring = false;
                for (int rr = r - hs->ring; rr <= r + hs->ring && !ring; rr++)
                    for (int cc = c - hs->ring; cc <= c + hs->ring && !ring; cc++)
                        ring = rr >= 0 && rr < PUZZLE_SIDE && cc >= 0 && cc < PUZZLE_SIDE &&
                               nbreak[rr * PUZZLE_SIDE + cc] > 0;
                ch = nbreak[i] > 0 ? 'x' : ring ? 'o' : 'd';
            }
            appendf(buf, sizeof(buf), &off, "%c", ch);
        }
        appendf(buf, sizeof(buf), &off, "\n");
    }
    #pragma omp critical(stdout_print)
    { fputs(buf, stdout); fflush(stdout); }
}

/* Repair the record's complete board `inc` in place (see the section comment).
 * proto carries the record's settings; rstat is seeded with inc and follows
 * each commit, for the heartbeat; `draw` draws each committed hole. */
static void run_holes_auto(Board *inc, const SearchCtx *proto, RecStat *rstat,
                           SearchLive *live, bool draw, HoleReport *rep) {
    memset(rep, 0, sizeof(*rep));
    rep->ended = "no hole improves";
    const int nt = g_search_parallel
                 ? (g_nthreads > 0 ? g_nthreads : omp_get_max_threads()) : 1;
    HoleSpec *plan = xmalloc((size_t)MAX_HOLES * sizeof(HoleSpec));
    HoleResult *res = xmalloc((size_t)MAX_HOLES * sizeof(HoleResult));
    int *bidx = xmalloc((size_t)MAX_HOLES * sizeof(int));
    int *hits = xmalloc((size_t)MAX_HOLES * sizeof(int));
    uint64_t *keys = xmalloc((size_t)MAX_HOLES * sizeof(uint64_t));
    HoleCacheEntry *cache = NULL;
    int n_cache = 0, cap_cache = 0;

    SearchCtx base_cx = *proto;
    base_cx.rec_live  = live;
    base_cx.rec_rstat = rstat;

    int conn = 0, B = 0;
    board_edge_counts(inc, &conn, &B);
    const int B0 = B;
    const double t0 = proto->record_start;
    bool noted_full = false;

    while (B > 0) {
        int n_units = 0;
        bool full = false;
        const int n = hole_plan(inc, plan, MAX_HOLES, &n_units, &full);
        rep->planned = n;
        if (full && !noted_full) {
            noted_full = true;
            #pragma omp critical(stdout_print)
            { printf("[%s] note: the hole plan stops at %d holes, so the units after the "
                     "first ones get fewer; a smaller --hole_cells plans them all.\n",
                     proto->tag, MAX_HOLES);
              fflush(stdout); }
        }
        if (draw && g_verbose) {
            #pragma omp critical(stdout_print)
            { printf("[%s] hole plan: %d broken, %d unit(s), %d hole(s) of %d-%d cells\n",
                     proto->tag, B, n_units, n, n > 0 ? plan[0].n_cells : 0,
                     n > 0 ? plan[n - 1].n_cells : 0);
              fflush(stdout); }
        }
        bool committed = false;
        int at = 0;
        while (at < n && !committed) {
            if (ratchet_out_of_time(proto->deadline)) break;
            /* The batch: the next HOLE_BATCH holes not in the cache, and the
             * cached gains met on the way. */
            int nb = 0, n_search = 0, from = at;
            while (at < n && n_search < HOLE_BATCH) {
                uint64_t key = hole_key(inc, &plan[at].cells);
                int hit = -1;
                for (int e = 0; e < n_cache && hit < 0; e++)
                    if (cache[e].key == key) hit = e;
                if (hit < 0 || cache[hit].outcome == HOLE_GAIN) {
                    keys[nb] = key;
                    hits[nb] = hit;
                    bidx[nb++] = at;
                    if (hit < 0) n_search++;
                } else {
                    rep->cached++;
                }
                at++;
            }
            if (nb == 0) continue;
            HoleResult *r = res;
            #pragma omp parallel for num_threads(nt) if (nt > 1) schedule(dynamic,1)
            for (int j = 0; j < nb; j++) {
                if (hits[j] >= 0) {                 /* a cached gain: re-apply it */
                    r[j].board = *inc;
                    hole_apply(&r[j].board, cache[hits[j]].gain, &plan[bidx[j]].cells);
                    int cc = 0, bb = 0;
                    board_edge_counts(&r[j].board, &cc, &bb);
                    r[j].outcome = bb < B ? HOLE_GAIN : HOLE_NOGAIN;
                    r[j].breaks  = bb;
                    r[j].cached  = true;
                    r[j].proved  = false;
                    r[j].ratchet = false;
                    continue;
                }
                if (ratchet_out_of_time(proto->deadline)) {
                    r[j].outcome = HOLE_UNFINISHED; r[j].cached = false;
                    r[j].ratchet = false; r[j].proved = false;
                    continue;
                }
                hole_search(inc, B, &plan[bidx[j]], bidx[j], &base_cx, &r[j]);
            }
            /* In plan order whatever the threads did. */
            int win = -1;
            for (int j = 0; j < nb; j++) {
                if (r[j].cached) {
                    rep->cached++;
                } else {
                    if (r[j].outcome != HOLE_UNFINISHED) rep->searched++;
                    if (r[j].outcome == HOLE_UNFINISHED) rep->unfinished++;
                    else if (r[j].outcome == HOLE_PROVED) rep->proved++;
                    else if (r[j].outcome == HOLE_NOGAIN) rep->nogain++;
                    else rep->better++;
                    if (r[j].outcome != HOLE_UNFINISHED) {
                        if (n_cache == cap_cache) {
                            cap_cache = cap_cache ? 2 * cap_cache : 64;
                            cache = xrealloc(cache, (size_t)cap_cache * sizeof(HoleCacheEntry));
                        }
                        cache[n_cache].key = keys[j];
                        cache[n_cache].outcome = r[j].outcome;
                        cache[n_cache].gain = NULL;
                        if (r[j].outcome == HOLE_GAIN) {
                            cache[n_cache].gain = xmalloc(sizeof(Board));
                            *cache[n_cache].gain = r[j].board;
                        }
                        n_cache++;
                    }
                }
                if (r[j].outcome == HOLE_GAIN && (win < 0 || r[j].breaks < r[win].breaks))
                    win = j;
            }
            if (g_verbose && draw) {
                #pragma omp critical(stdout_print)
                { printf("[%s] holes %d-%d of %d: %d searched or re-applied; t=%.1fs\n",
                         proto->tag, from + 1, at, n, nb, omp_get_wtime() - t0);
                  fflush(stdout); }
            }
            if (win < 0) continue;

            const HoleSpec *hs = &plan[bidx[win]];
            const int before = B;
            Board prev = *inc;
            *inc = r[win].board;
            board_edge_counts(inc, &conn, &B);
            if (B != r[win].breaks)
                fatal("internal error: a committed hole has %d breaks, expected %d",
                      B, r[win].breaks);
            rep->gains++;
            committed = true;
            int bp = 0;
            if (B > 0) board_break_stats(inc, NULL, &bp);
            omp_set_lock(&g_best_lock);
            rstat->best_connected    = conn;
            rstat->best_broken       = B;
            rstat->best_break_pieces = bp;
            if (rstat->best_board) *rstat->best_board = *inc;
            omp_unset_lock(&g_best_lock);
            write_checkpoint_line(inc, proto->config_id);
            #pragma omp critical(stdout_print)
            { printf("[%s] hole gain: broken %d -> %d (hole %d/%d: %d cells, %d donor(s), "
                     "ring %d, %d unit(s), %s)  t=%.1fs\n",
                     proto->tag, before, B, bidx[win] + 1, n, hs->n_cells, hs->n_donors,
                     hs->ring, hs->n_units,
                     r[win].cached ? "cached" : r[win].ratchet ? "ratchet" : "exhaustive",
                     omp_get_wtime() - t0);
              fflush(stdout); }
            if (draw && g_verbose) draw_hole_map(proto->tag, &prev, hs);
        }
        if (!committed) {
            if (ratchet_out_of_time(proto->deadline)) {
                rep->ended = g_stop ? "stopped" : "time limit";
                search_request_stop(live, STOP_TIMEOUT);
            }
            break;
        }
    }
    if (B == 0) rep->ended = "no broken edge left";
    rep->removed = B0 - B;
    for (int e = 0; e < n_cache; e++) free(cache[e].gain);
    free(cache);
    free(keys);
    free(hits);
    free(bidx);
    free(res);
    free(plan);
}

/* -- Per-record processing ---------------------------------------------------- */

/* -- Forcing the clues on ------------------------------------------------------ */

typedef enum {
    CLUE_APPLY_OK = 0,
    CLUE_APPLY_NO_ORIENT,   /* unclued board and no --clue_orient to fall back on */
    CLUE_APPLY_CONFLICT     /* a cell is taken, or a clue piece is stranded elsewhere */
} ClueApplyResult;

/* Where a placed piece currently sits, for the diagnostic on the error path. */
static bool clue_find_piece(const Board *b, int pid, int *row, int *col) {
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            if (b->cell[r][c].piece_id == (int16_t)pid) { *row = r; *col = c; return true; }
    return false;
}

/*
 * Put every enabled clue of this board's orientation onto its cell, in the
 * SEARCH frame (the board has already been turned by --rotate).
 *
 * Choosing the orientation is not a free choice.  This tool only ever fills
 * empty cells -- it cannot move or re-spin a piece that is already placed -- so
 * a board that already carries a clue has committed to that orientation, and
 * --clue_orient cannot overrule it without making the board unsatisfiable.  The
 * centre clue settles it alone, because its cell differs across all four
 * orientations; the corner clues share the same four cells and differ only in
 * which piece sits where, so they decide only when the centre is absent or not
 * enabled.  An unclued board is equally compatible with all four, and that is
 * the one case where --clue_orient has to supply the answer.
 *
 * Anything that cannot be satisfied is a conflict, never a silent skip: the
 * whole point of the flags is that the finished board carries the clues.
 */
static ClueApplyResult clue_apply(Board *b, int *n_placed, int *orient_out,
                                  int *added_out, int *already_out,
                                  char *why, size_t why_sz) {
    *orient_out = -1; *added_out = 0; *already_out = 0;

    int hit[CLUE_ORIENTS] = {0, 0, 0, 0};
    int centre_orient = -1;
    for (int o = 0; o < CLUE_ORIENTS; o++) {
        for (int k = 0; k < CLUE_N; k++) {
            if (!clue_entry_enabled(k)) continue;
            const ClueCell *cc = &g_clue[o][k];
            const Oriented *cell = &b->cell[cc->row][cc->col];
            if (cell->piece_id == (int16_t)cc->piece && cell->rotation == cc->spin) {
                hit[o]++;
                if (k == 0) centre_orient = o;
            }
        }
    }

    int orient = centre_orient;
    if (orient < 0) {
        int best = 0;
        for (int o = 0; o < CLUE_ORIENTS; o++)
            if (hit[o] > best) { best = hit[o]; orient = o; }
    }
    if (orient < 0) {
        if (g_clue_orient < 0) return CLUE_APPLY_NO_ORIENT;
        orient = clue_orient_in_search_frame(g_clue_orient, g_rotation);
    }
    *orient_out = orient;

    for (int k = 0; k < CLUE_N; k++) {
        if (!clue_entry_enabled(k)) continue;
        const ClueCell *cc = &g_clue[orient][k];
        int r = cc->row, c = cc->col, pid = (int)cc->piece, spin = (int)cc->spin;
        const Oriented *cell = &b->cell[r][c];

        if (cell->piece_id == (int16_t)pid && cell->rotation == (uint8_t)spin) {
            (*already_out)++;
            continue;
        }
        if (cell->piece_id != EMPTY_PIECE) {
            snprintf(why, why_sz,
                     "clue cell (r=%d,c=%d) must hold piece %d spin %d but holds piece %d spin %u",
                     r, c, pid, spin, (int)cell->piece_id, (unsigned)cell->rotation);
            return CLUE_APPLY_CONFLICT;
        }
        if (used_test(b->used, pid)) {
            int pr = -1, pc = -1;
            clue_find_piece(b, pid, &pr, &pc);
            snprintf(why, why_sz,
                     "clue piece %d belongs at (r=%d,c=%d) but is already placed at (r=%d,c=%d)",
                     pid, r, c, pr, pc);
            return CLUE_APPLY_CONFLICT;
        }
        board_place(b, r, c, pid, spin);
        (*n_placed)++;
        (*added_out)++;
    }
    return CLUE_APPLY_OK;
}

/* Matched internal edges of a CSV-frame board; -1 when the arrays are not a board. */
static int csv_board_score(const int pos[NUM_PIECES], const int rot[NUM_PIECES]) {
    Board b; int n = 0; char why[160];
    if (!board_from_csv(&b, pos, rot, &n, why, sizeof(why))) return -1;
    int conn = 0, brk = 0;
    board_edge_counts(&b, &conn, &brk);
    return conn;
}

/* Copy a --resume input row to output.csv as it was read (done, or mismatched),
 * with a status row under --status. */
static void resume_copy_row(const char *config_id_str, long long sol_id,
                            const char *ident, const int pos[NUM_PIECES],
                            const int rot[NUM_PIECES], const char *status) {
    emit_output_row(config_id_str, sol_id, ident, pos, rot, csv_board_score(pos, rot));
    DfsStats st0; stats_init(&st0);
    FeasIssue fi0; memset(&fi0, 0, sizeof(fi0)); fi0.code = FEAS_OK;
    write_status_csv(config_id_str, sol_id, true, status, 0, 0, 0, 0.0, 0,
                     &fi0, &st0, NULL, 0, 0, 0, 0, -1, -1, 0);
}

/* --holes auto: one validated row.  A complete board with breaks goes through
 * run_holes_auto(); anything else is written as read.  The row written is the
 * best complete board, never worse than the one read. */
static void process_auto(const char *config_id_str, long long field2, long long row,
                         const char *tag, const Board *base, int n_placed,
                         int input_connected, int input_breaks, double t0) {
    DfsStats *st0 = xmalloc(sizeof(DfsStats));
    stats_init(st0);
    FeasIssue fi0; memset(&fi0, 0, sizeof(fi0)); fi0.code = FEAS_OK;
    if (n_placed < NUM_PIECES || input_breaks == 0) {
        const bool partial = n_placed < NUM_PIECES;
        if (partial) {
            #pragma omp atomic
            g_cnt_auto_partial++;
        } else {
            #pragma omp atomic
            g_cnt_auto_perfect++;
        }
        #pragma omp critical(stdout_print)
        {
            if (partial)
                printf("[%s] not a complete board (%d empty cells): --holes auto repairs "
                       "complete boards; written unchanged.\n", tag, NUM_PIECES - n_placed);
            else
                printf("[%s] no broken edge; written unchanged.\n", tag);
            fflush(stdout);
        }
        write_stream_best(base, config_id_str);
        write_status_csv(config_id_str, field2, true, partial ? "not_complete" : "perfect",
                         n_placed, NUM_PIECES - n_placed, 0, omp_get_wtime() - t0, 0,
                         &fi0, st0, NULL, 0, n_placed, input_connected, input_breaks,
                         -1, -1, 0);
        free(st0);
        return;
    }

    const double eff = g_time_limit_sec < 0.0 ? TIME_LIMIT_DEFAULT : g_time_limit_sec;
    Board inc = *base, rbest;
    RecStat rstat;
    hole_rstat_init(&rstat, &rbest, &inc);
    SearchLive live;
    search_live_init(&live);
    SearchCtx cx;
    memset(&cx, 0, sizeof(cx));
    cx.config_id    = config_id_str;
    cx.row          = row;
    cx.tag          = tag;
    cx.mode         = g_order_mode;
    cx.record_start = t0;
    cx.deadline     = eff > 0.0 ? t0 + eff : 0.0;
    cx.collect      = true;
    const bool example = g_verbose && !atomic_exchange(&g_example_claimed, 1);

    HoleReport rep;
    run_holes_auto(&inc, &cx, &rstat, &live, example, &rep);
    write_stream_best(&inc, config_id_str);

    int conn = 0, brk = 0;
    board_edge_counts(&inc, &conn, &brk);
    const bool timed = strcmp(rep.ended, "time limit") == 0 || strcmp(rep.ended, "stopped") == 0;
    const char *outcome = rep.gains > 0 ? "improved" : !timed ? "unchanged"
                        : g_stop ? "stopped" : "time_limit";
    if (rep.gains > 0) {
        #pragma omp atomic
        g_cnt_auto_improved++;
        #pragma omp atomic
        g_auto_removed += (uint64_t)rep.removed;
    } else {
        #pragma omp atomic
        g_cnt_auto_unchanged++;
    }
    char cached[48] = "";
    if (rep.cached > 0) snprintf(cached, sizeof(cached), ", %d skipped (unchanged)", rep.cached);
    const double elapsed = omp_get_wtime() - t0;
    #pragma omp critical(stdout_print)
    {
        printf("[%s] %s%s  t=%.3fs  score %d -> %d  broken %d -> %d  holes: %d searched "
               "(%d better, %d proved, %d no gain)%s, %d committed; ended: %s\n",
               tag, outcome, rep.gains > 0 && timed ? " (time limit)" : "", elapsed,
               input_connected, conn, input_breaks, brk, rep.searched, rep.better,
               rep.proved, rep.nogain, cached, rep.gains, rep.ended);
        fflush(stdout);
    }
    write_status_csv(config_id_str, field2, true,
                     rep.gains > 0 ? "improved" : timed ? "cutoff" : "unchanged",
                     n_placed, 0, 0, elapsed, (uint64_t)rep.gains, &fi0, st0, NULL, 0,
                     NUM_PIECES, conn, brk, -1, -1, 0);
    free(st0);
}

/* `resume_id` is the row's resume identifier under --resume, else NULL. */
static void process_line(const char *config_id_str, long long field2, long long row,
                         const int pos[NUM_PIECES], const int rot[NUM_PIECES],
                         const char *resume_id) {
    double t0 = omp_get_wtime();

    #pragma omp atomic
    g_records_processed++;
    char tag[CONFIG_ID_LEN + 48];
    row_tag(tag, sizeof(tag), row, config_id_str);

    char rec_buf[REC_BUF_BYTES];
    size_t rec_off = 0;

    /* -- Reconstruct board from CSV (rotation applied), then holes (in the
     *    rotated frame, per user specification) -- */
    Board base;
    int n_placed = 0;
    int holes_applied = 0;
    char why[512]; why[0] = '\0';

    /* -- --resume: a row with an identifier continues an earlier search.  Its
     * start board is the row's board with the identifier's open cells lifted;
     * --holes and the clues are not applied again (they were, when the search
     * began).  The row's own board is the best over the earlier runs and is
     * carried, so the row written below is never worse. -- */
    ResumeId rid;
    Board carried;
    bool resumed = false;
    if (resume_id) {
        if (!resume_parse(resume_id, &rid, why, sizeof(why)))
            fatal("internal error: the identifier of cfg=%s was accepted at load but not "
                  "now: %s", config_id_str, why);
        if (rid.done) {
            #pragma omp atomic
            g_cnt_resume_done_in++;
            DfsStats st0; stats_init(&st0);       /* not written: its file keeps it */
            FeasIssue fi0; memset(&fi0, 0, sizeof(fi0)); fi0.code = FEAS_OK;
            write_status_csv(config_id_str, field2, true, "resume_done", 0, 0, 0, 0.0, 0,
                             &fi0, &st0, NULL, 0, 0, 0, 0, -1, -1, 0);
            return;
        }
        int spos[NUM_PIECES], srot[NUM_PIECES], n_carried = 0;
        for (int p = 0; p < NUM_PIECES; p++) {
            bool lift = pos[p] >= 0 && pos[p] < NUM_PIECES && rid.open[pos[p]];
            spos[p] = lift ? CSV_UNPLACED : pos[p];
            srot[p] = lift ? 0 : rot[p];
        }
        if (resume_start_sum(spos, srot) != rid.start ||
            !board_from_csv(&base, spos, srot, &n_placed, why, sizeof(why)) ||
            !board_from_csv(&carried, pos, rot, &n_carried, why, sizeof(why))) {
            #pragma omp atomic
            g_cnt_resume_mismatch++;
            #pragma omp critical(stdout_print)
            {
                printf("[%s] RESUME MISMATCH: the board is not the one its "
                       "identifier was written for (start= differs); copied unsearched.\n",
                       tag);
                fflush(stdout);
            }
            resume_copy_row(config_id_str, field2, resume_id, pos, rot, "resume_mismatch");
            return;
        }
        resumed = true;
    } else if (!build_initial_board(pos, rot, &base, &n_placed, &holes_applied, why, sizeof(why))) {
        #pragma omp atomic
        g_cnt_invalid++;
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] INVALID: %s\n",
                tag, why);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); }
        DfsStats st0; stats_init(&st0);
        FeasIssue fi0; memset(&fi0,0,sizeof(fi0)); fi0.code=FEAS_OK;
        write_status_csv(config_id_str, field2, false, "invalid",
                                n_placed, 0, 0, omp_get_wtime()-t0, 0,
                                &fi0, &st0, NULL, 0, n_placed, 0, 0,
                                -1, -1, 0);
        return;
    }

    /* -- Force the published clue pieces on -------------------------------------
     *
     * Deliberately placed here: after --rotate, after --holes (which may have
     * just freed a clue piece and so made it placeable) and after main's
     * duplicate pass, but before the break count, the validator, the budget
     * check and the search sequence.  That ordering is what makes a break the
     * clues themselves create behave exactly like an input break -- same
     * warning, same budget, same drop -- and what turns the clue cells into
     * constraints on the DFS rather than cells it has to fill. */
    int clue_orient_used = -1, clues_added = 0, clues_already = 0;
    if (g_clue_mask && !resumed) {
        ClueApplyResult cr = clue_apply(&base, &n_placed, &clue_orient_used,
                                        &clues_added, &clues_already, why, sizeof(why));
        if (cr != CLUE_APPLY_OK) {
            #pragma omp atomic
            g_cnt_clue_conflict++;
            appendf(rec_buf, sizeof(rec_buf), &rec_off,
                    "[%s] DROPPED (clues): %s; not searched, not written.\n",
                    tag,
                    cr == CLUE_APPLY_NO_ORIENT
                      ? "board carries no clue, so its orientation cannot be read off it"
                        " -- pass --clue_orient 0..3"
                      : why);
            #pragma omp critical(stdout_print)
            { fputs(rec_buf, stdout); fflush(stdout); }
            DfsStats st0; stats_init(&st0);
            FeasIssue fi0; memset(&fi0,0,sizeof(fi0)); fi0.code=FEAS_OK;
            write_status_csv(config_id_str, field2, false, "clue_conflict",
                             n_placed, 0, holes_applied, omp_get_wtime()-t0, 0,
                             &fi0, &st0, NULL, 0, n_placed, 0, 0, -1, -1, 0);
            return;
        }
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] clues: orientation %d, %d placed, %d already in place.\n",
                tag,
                (clue_orient_used + g_rotation) % CLUE_ORIENTS, clues_added, clues_already);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }

    /* -- Save initial board (after holes and clues, in rotated frame) -- */
    Board initial_board = base;
    int initial_n_placed = n_placed;

    /* Edges already present in the input partial (broken==0 for exact/beam
     * input; may be >0 when re-reading mismatch output or imperfect Stage-B
     * partials). */
    int input_breaks = 0, input_connected = 0;
    board_edge_counts(&base, &input_connected, &input_breaks);

    /* -- Validate resulting partial board.  Input internal mismatches are
     *    ALWAYS accepted (only the gray-0 frame rule and the placed-count are
     *    strict); a warning is emitted below so they are never silent. -- */
    if (!validate_partial_board_ex(&base, n_placed, 480, why, sizeof(why))) {
        #pragma omp atomic
        g_cnt_invalid++;
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] INVALID (post-holes): %s\n",
                tag, why);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); }
        DfsStats st0; stats_init(&st0);
        FeasIssue fi0; memset(&fi0,0,sizeof(fi0)); fi0.code=FEAS_OK;
        write_status_csv(config_id_str, field2, false, "invalid",
                                n_placed, 0, holes_applied, omp_get_wtime()-t0, 0,
                                &fi0, &st0, NULL, 0, n_placed, input_connected, input_breaks,
                                -1, -1, 0);
        return;
    }

    /* --holes auto: the board is repaired hole by hole; the ceiling is its own. */
    if (g_holes_auto) {
        process_auto(config_id_str, field2, row, tag, &base, n_placed,
                     input_connected, input_breaks, t0);
        return;
    }

    /* -- Drop records whose input already exceeds the TOTAL break budget --
     * --breaks is the absolute ceiling on broken edges in the finished
     * board; input breaks count against it.  If the input alone already has more
     * breaks than allowed, no completion can satisfy the budget, so skip it
     * without searching (its own status/counter, never a silent no_solution). */
    if (input_breaks > g_max_mismatch) {
        #pragma omp atomic
        g_cnt_dropped++;
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] DROPPED: input has %d broken edge(s) > "
                "--breaks %d (total budget); not searched.\n",
                tag, input_breaks, g_max_mismatch);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); }
        if (g_resume) resume_emit(config_id_str, resumed,
                                  resumed ? &carried : &base, &base, NULL);
        else          write_stream_best(&base, config_id_str);
        DfsStats st0; stats_init(&st0);
        FeasIssue fi0; memset(&fi0,0,sizeof(fi0)); fi0.code=FEAS_OK;
        write_status_csv(config_id_str, field2, true, "dropped",
                                n_placed, NUM_PIECES - n_placed, holes_applied,
                                omp_get_wtime()-t0, 0, &fi0, &st0, NULL, 0,
                                n_placed, input_connected, input_breaks,
                                -1, -1, 0);
        return;
    }

    /* -- Warn if the input partial already carries broken edges -- */
    if (input_breaks > 0) {
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] WARNING: input partial has %d broken edge(s) "
                "(connected=%d); accepted as sunk, counted toward the total budget.\n",
                tag, input_breaks, input_connected);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }

    /* -- Build search sequence (reporting copy, in the chosen static order) -- */
    Cell seq[MAX_SEQ_LEN];
    int  n_seq = 0;
    build_search_sequence_ordered(&base, seq, &n_seq, g_order_mode);

    /* -- --early_release: this record's K.  For a named cell, the number of
     *    searched cells after it in the (static) order; the cell is turned
     *    into the search frame first, as apply_rotation_k() turns a board. -- */
    int8_t layer[PUZZLE_SIDE][PUZZLE_SIDE];
    if (g_order_mode == ORD_FRONTIER) frontier_layers(&base, layer);
    int release_k = g_early_release;
    int rel_r = -1, rel_c = -1;             /* the release cell, search frame */
    if (g_release_row >= 0) {
        int rr = g_release_row, rc = g_release_col;
        for (int q = 0; q < g_rotation; q++) { int t = rc; rc = PUZZLE_SIDE - 1 - rr; rr = t; }
        int at = -1;
        for (int i = 0; i < n_seq; i++)
            if (seq[i].row == rr && seq[i].col == rc) { at = i; break; }
        if (at < 0) {
            #pragma omp atomic
            g_cnt_release_closed++;
            appendf(rec_buf, sizeof(rec_buf), &rec_off,
                    "[%s] release cell (r=%d,c=%d) is not open on this "
                    "board; not searched, not written.\n",
                    tag, g_release_row, g_release_col);
            #pragma omp critical(stdout_print)
            { fputs(rec_buf, stdout); fflush(stdout); }
            DfsStats st0; stats_init(&st0);
            FeasIssue fi0; memset(&fi0,0,sizeof(fi0)); fi0.code=FEAS_OK;
            write_status_csv(config_id_str, field2, true, "release_cell_closed",
                             n_placed, n_seq, holes_applied, omp_get_wtime()-t0, 0,
                             &fi0, &st0, NULL, 0, n_placed, input_connected, input_breaks,
                             -1, -1, 0);
            return;
        }
        release_k = n_seq - at - 1;
        rel_r = rr; rel_c = rc;
        if (g_order_mode == ORD_FRONTIER) {     /* after the cell's whole layer */
            release_k = 0;
            for (int i = 0; i < n_seq; i++)
                if (layer[(int)seq[i].row][(int)seq[i].col] > layer[rr][rc]) release_k++;
        }
    }
    const bool soft_completion = order_uses_soft_completion(g_order_mode);

    /* -- One example row, the first to get here: --verbose draws its board
     * before the search and the row written after it (a board for every row
     * made the log unusable on many rows), and --order frontier prints its
     * layer map, verbose or not. -- */
    const bool example = (g_verbose || g_order_mode == ORD_FRONTIER) &&
                         !atomic_exchange(&g_example_claimed, 1);
    if (example && g_order_mode == ORD_FRONTIER)
        print_frontier_map(tag, (const int8_t (*)[PUZZLE_SIDE])layer, rel_r, rel_c, release_k);
    if (example && g_verbose && order_is_side_growth(g_order_mode)) {
        #pragma omp critical(stdout_print)
        { print_side_sequence_preview(seq, n_seq); fflush(stdout); }
    }
    if (example && g_verbose) {
        char title[CONFIG_ID_LEN + 200];
        snprintf(title, sizeof(title),
                 "=== INITIAL BOARD [%s]  placed=%d/%d  empty=%d  holes=%d%s ===",
                 tag, n_placed, NUM_PIECES, n_seq, holes_applied,
                 g_rotation > 0 ? " (rotated frame)" : "");
        #pragma omp critical(stdout_print)
        { print_board_ascii(stdout, &initial_board, title); fflush(stdout); }
    }

    int  total_budget = g_max_mismatch;     /* absolute ceiling; input breaks count in */
    bool collect = (g_max_mismatch > 0 || input_breaks > 0);

    /* stuck + a nonzero budget selects the greedy dive engine.  A zero budget is
     * an exact search, which is independent of break mode and must keep the full
     * backtracking DFS. */
    const bool greedy_mode = (g_break_mode == BREAK_STUCK && g_max_mismatch > 0);
    /* ratchet + a nonzero budget: run_ratchet() instead of the ladder. */
    const bool ratchet_mode = (g_break_mode == BREAK_RATCHET && g_max_mismatch > 0);
    /* schedule (main() requires a nonzero budget): run_schedule(). */
    const bool sched_mode = (g_break_mode == BREAK_SCHEDULE);

    /* Root FC state supplies both exact domains and the incrementally maintained
     * colour/type demand used by every later node. */
    FcState root_fc;
    fc_init(&root_fc, &base);
    FeasIssue init_issue; memset(&init_issue,0,sizeof(init_issue)); init_issue.code=FEAS_OK;
    bool initial_feasible = !g_colour_count ||
                            remaining_feasibility_ex(&base, &root_fc, &init_issue,
                                                     total_budget - input_breaks);
    if (initial_feasible && root_fc.zero_domains > total_budget - input_breaks) {
        memset(&init_issue, 0, sizeof(init_issue));
        init_issue.code = FEAS_EMPTY_DOMAIN;
        init_issue.required = root_fc.zero_domains;
        init_issue.available = total_budget - input_breaks;
        init_issue.remainder = init_issue.available - init_issue.required;
        initial_feasible = false;
    }
    int root_edge_deficit = 0;
    if (initial_feasible && g_edge_supply) {
        root_edge_deficit = edge_supply_deficit(&base);
        if (root_edge_deficit > total_budget - input_breaks) {
            memset(&init_issue, 0, sizeof(init_issue));
            init_issue.code = FEAS_EDGE_SUPPLY;
            init_issue.required = root_edge_deficit;
            init_issue.available = total_budget - input_breaks;
            init_issue.remainder = init_issue.available - init_issue.required;
            initial_feasible = false;
        }
    }

    if (!initial_feasible) {
        char desc[256]; describe_feas(&init_issue, desc, sizeof(desc));
        #pragma omp atomic
        g_cnt_infeasible++;
        #pragma omp critical(feas_cnt_update)
        { if (init_issue.code < 6) g_feas_code_cnt[(int)init_issue.code]++; }

        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] completion-infeasible within the requested budget%s: "
                "placed=%d/%d empty=%d holes=%d reason=%s\n",
                tag,
                soft_completion ? ", continuing exact best-partial growth" : "",
                n_placed, NUM_PIECES, n_seq, holes_applied, desc);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }

    /* -- Search: iterative deepening over the TOTAL broken-edge budget --
     * Levels run k = input_breaks .. g_max_mismatch; the search stops at the
     * first level that completes the board, so the broken-edge count is minimal.
     * `collect` is true whenever the board may carry breaks (g_max_mismatch>0, or
     * the input already has breaks); then complete boards are gathered for the
     * summary.  When false (pure input, g_max_mismatch==0) the strict path
     * enumerates solutions directly.
     *
     * All levels share the one per-record deadline.  A timed-out lower level may
     * still widen to a higher mismatch budget only while that same deadline has
     * time remaining. */
    /* E555 interprets --time_limit as one total per-record budget, not one fresh
     * window per mismatch level.  Unset means unlimited for exact search and the
     * conservative default only for mismatch search. */
    double eff_limit = g_time_limit_sec;
    if (eff_limit < 0.0)               /* schedule: its node caps bound it */
        eff_limit = (g_max_mismatch > 0 && !sched_mode) ? TIME_LIMIT_DEFAULT : 0.0;
    double record_deadline = (eff_limit > 0.0) ? (t0 + eff_limit) : 0.0;

    /* Per-record running best, seeded with the input board's own edge stats and
     * board, so a record whose search adds nothing streams back its input line. */
    int input_break_pieces = 0;
    if (input_breaks > 0) board_break_stats(&base, NULL, &input_break_pieces);
    Board rstat_best = base;
    RecStat rstat;
    atomic_init(&rstat.best_total, initial_n_placed);
    rstat.best_connected = input_connected;
    rstat.best_broken = input_breaks;
    rstat.best_break_pieces = input_break_pieces;
    rstat.deepest_row = -1;
    rstat.deepest_col = -1;
    rstat.best_board = &rstat_best;
    rstat.ckpt_next  = omp_get_wtime() + CKPT_MIN_INTERVAL_SEC;
    rstat.ckpt_dirty = false;

    /* Hall/deficiency lower bound at the record root.  root_deficiency
     * additional broken edges are provably forced (see hall_prune), so budget
     * levels below input_breaks + root_deficiency cannot complete: start the
     * iterative deepening there instead of proving each hopeless level empty.
     * Classic mode only; --jump ignores completion-death by design. */
    int root_deficiency = 0;
    if (initial_feasible && !soft_completion &&
        g_hall_mode != HALL_OFF && n_seq > 0)
        hall_prune(&root_fc, seq, n_seq, INT_MAX, &root_deficiency);
    /* --edge_supply: its root deficit bounds the levels the same way, and the
     * DFS relies on it (it checks the deficit only where it can move). */
    int root_closing = initial_feasible && g_closing_cut ? closing_root(&base, seq, n_seq) : 0;
    int k_start = input_breaks + (root_edge_deficit > root_deficiency
                                  ? root_edge_deficit : root_deficiency);
    if (input_breaks + root_closing > k_start) k_start = input_breaks + root_closing;
    bool hall_impossible = (!soft_completion && k_start > total_budget);
    if (root_deficiency > 0) {
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] root Hall deficiency=%d: any completion needs "
                ">= %d additional broken edge(s); first admissible total k=%d%s.\n",
                tag, root_deficiency, root_deficiency, k_start,
                hall_impossible ? " (outside the requested budget)" : "");
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }
    if (root_edge_deficit > root_deficiency) {
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] root edge supply deficit=%d: any completion needs "
                ">= %d additional broken edge(s); first admissible total k=%d.\n",
                tag, root_edge_deficit, root_edge_deficit, k_start);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }

    if (root_closing > root_deficiency) {
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] root closing cut=%d: any completion needs "
                ">= %d additional broken edge(s); first admissible total k=%d%s.\n",
                tag, root_closing, root_closing, k_start,
                hall_impossible ? " (outside the requested budget)" : "");
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }

    /* In classic mode these are proofs about every completion: no DFS, the
     * input board is written unchanged with the proof. */
    if (!soft_completion && (!initial_feasible || hall_impossible)) {
        if (hall_impossible) {
            #pragma omp atomic
            g_cnt_hall_infeasible++;
        }
        #pragma omp atomic
        g_cnt_no_solution++;
        if (g_resume) resume_emit(config_id_str, resumed,
                                  resumed ? &carried : &base, &base, NULL);
        else          write_stream_best(&base, config_id_str);
        double elapsed0 = omp_get_wtime() - t0;
        DfsStats st0; stats_init(&st0);
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] ROOT-INFEASIBLE: no DFS run; best remains %d/%d "
                "connected=%d broken=%d t=%.6fs  no_solution\n",
                tag, n_placed, NUM_PIECES,
                input_connected, input_breaks, elapsed0);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); }
        write_status_csv(config_id_str, field2, true, "no_solution",
                                n_placed, n_seq, holes_applied, elapsed0, 0,
                                &init_issue, &st0, seq, n_seq,
                                n_placed, input_connected, input_breaks,
                                -1, -1, root_deficiency);
        return;
    }

    uint64_t local_solutions = 0;
    DfsStats stats, total_stats;
    stats_init(&stats);
    stats_init(&total_stats);
    SearchLive live; search_live_init(&live);
    MismatchResult mres = {0}; mres_init(&mres);
    bool timed_out = false;
    /* --resume: --breaks 0 is required (schedule aside, whose restarts take
     * the cursor in turn), so the loop below runs one level and one lds pass,
     * and this one cursor follows the whole record. */
    ResumeCursor rcur;
    resume_cursor_init(&rcur, resumed ? &rid : NULL);

    /* -- stuck mode: greedy dives instead of the deepening ladder -------------- *
     * Every dive completes, so there is no budget to deepen through and no proof
     * to construct.  Run the batch, keep the best boards, and fall through to the
     * shared reporting path with mres populated exactly as a mismatch level would
     * have left it. */
    if (greedy_mode) {
        DiveStats ds;
        memset(&ds, 0, sizeof(ds));
        run_greedy_restarts(&base, seq, n_seq, (uint64_t)row,
                            record_deadline, &mres, &ds);
        local_solutions = (uint64_t)ds.dives;
        #pragma omp atomic
        g_total_solutions += (uint64_t)ds.dives;   /* every dive is a completion */

        /* Feed only the winner to the shared best-partial machinery: one
         * g_best_lock acquisition per record instead of one per dive. */
        if (mres.found) {
            const Board *w = &mres.items[0].board;
            int conn = 0, brk = 0;
            board_edge_counts(w, &conn, &brk);
            try_update_best(w, &initial_board, initial_n_placed,
                            NUM_PIECES, NUM_PIECES - initial_n_placed,
                            conn, brk, -1, -1,
                            config_id_str, row, &rstat, false);
        }

        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] [dive] %lld dives in %.2fs (%.0f/s)  "
                "breaks best=%d median=%d worst=%d  distinct_boards=%lld\n",
                tag, ds.dives, ds.seconds,
                ds.seconds > 0.0 ? (double)ds.dives / ds.seconds : 0.0,
                ds.best_breaks, ds.median_breaks, ds.worst_breaks, ds.distinct);
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }

        if (g_stop || (record_deadline > 0.0 && omp_get_wtime() > record_deadline))
            search_request_stop(&live, STOP_TIMEOUT);
    }

    RatchetReport rrep;
    memset(&rrep, 0, sizeof(rrep));
    if (ratchet_mode) {
        SearchCtx cx;
        memset(&cx, 0, sizeof(cx));
        cx.config_id        = config_id_str;
        cx.row              = row;
        cx.tag              = tag;
        cx.initial_board    = &initial_board;
        cx.mode             = g_order_mode;
        cx.k_budget         = total_budget;
        cx.record_start     = t0;
        cx.deadline         = record_deadline;
        cx.collect          = collect;
        cx.layer            = (const int8_t (*)[PUZZLE_SIDE])layer;
        run_ratchet(&base, &cx, &rstat, &live, &local_solutions, &total_stats, &mres, &rrep,
                    g_search_parallel ? (g_nthreads > 0 ? g_nthreads : omp_get_max_threads()) : 1);

        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] ratchet: %d step(s), %lld exact search(es), %lld rollout dive(s), "
                "broken %d -> %d; ended: %s",
                tag, rrep.steps, rrep.searches, rrep.dives, input_breaks, rstat.best_broken,
                rrep.ended);
        if (rrep.stuck_row >= 0 && strcmp(rrep.ended, "complete") != 0)
            appendf(rec_buf, sizeof(rec_buf), &rec_off, " (last stuck cell r=%d,c=%d)",
                    rrep.stuck_row, rrep.stuck_col);
        appendf(rec_buf, sizeof(rec_buf), &rec_off, "\n");
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }

    SchedReport srep;
    memset(&srep, 0, sizeof(srep));
    if (sched_mode) {
        SearchCtx cx;
        memset(&cx, 0, sizeof(cx));
        cx.config_id        = config_id_str;
        cx.row              = row;
        cx.tag              = tag;
        cx.initial_board    = &initial_board;
        cx.mode             = g_order_mode;
        cx.k_budget         = total_budget;
        cx.record_start     = t0;
        cx.deadline         = record_deadline;
        cx.collect          = collect;
        cx.layer            = (const int8_t (*)[PUZZLE_SIDE])layer;
        run_schedule(&base, &cx, &rstat, &live, g_resume ? &rcur : NULL,
                     resumed ? &rid : NULL, &local_solutions, &total_stats, &mres, &srep,
                     g_search_parallel ? (g_nthreads > 0 ? g_nthreads : omp_get_max_threads()) : 1);

        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "[%s] schedule: tail %d cells, %d break(s) unlocked after %s cells; "
                "%d restart(s), %.1fM nodes, %" PRIu64 " completion(s)",
                tag, srep.tail, srep.k, srep.unlock, srep.restarts,
                (double)srep.nodes / 1e6, srep.completions);
        if (srep.best_breaks >= 0)
            appendf(rec_buf, sizeof(rec_buf), &rec_off, ", best %d broken (restart %d)",
                    srep.best_breaks, srep.best_restart);
        appendf(rec_buf, sizeof(rec_buf), &rec_off, "\n");
        if (g_verbose && n_seq > 0) {
            /* Where the nodes went, by tail depth: Verhaard's dashboard. */
            const int nb = n_seq < 8 ? n_seq : 8;
            uint64_t tot = 0, bucket[8] = {0};
            int peak = 0;
            for (int d = 0; d <= n_seq; d++) {
                tot += total_stats.visits[d];
                bucket[(d * nb) / (n_seq + 1)] += total_stats.visits[d];
                if (total_stats.visits[d] > total_stats.visits[peak]) peak = d;
            }
            appendf(rec_buf, sizeof(rec_buf), &rec_off,
                    "  schedule nodes by tail depth (peak at %d of %d):", peak, n_seq);
            for (int q = 0; q < nb; q++)
                appendf(rec_buf, sizeof(rec_buf), &rec_off, " %d-%d %.0f%%",
                        (q * (n_seq + 1)) / nb, ((q + 1) * (n_seq + 1)) / nb - 1,
                        tot ? 100.0 * (double)bucket[q] / (double)tot : 0.0);
            appendf(rec_buf, sizeof(rec_buf), &rec_off, "\n");
        }
        #pragma omp critical(stdout_print)
        { fputs(rec_buf, stdout); fflush(stdout); rec_off = 0; rec_buf[0] = '\0'; }
    }

    for (int k = (greedy_mode || ratchet_mode || sched_mode) ? total_budget + 1 : k_start;
         k <= total_budget; k++) {
        stats_init(&stats);
        search_stop_init(&live);
        mres_init(&mres);
        uint64_t lsol = 0;

        double level_deadline = record_deadline;

        /* lds: iterate the voluntary-break allowance D inside this level's one
         * time window.  D=0 first (~stuck speed); each D+1 widens toward the
         * any-mode tree.  Other modes run a single pass with D unused. */
        int d_hi = 0;
        if (g_break_mode == BREAK_LDS && k > input_breaks) {
            d_hi = k - input_breaks;
            if (g_lds_max >= 0 && g_lds_max < d_hi) d_hi = g_lds_max;
        }

        bool found = false;
        for (int D = 0; D <= d_hi; D++) {
            SearchCtx cx;
            memset(&cx, 0, sizeof(cx));
            cx.config_id        = config_id_str;
            cx.row              = row;
            cx.tag              = tag;
            cx.initial_n_placed = initial_n_placed;
            cx.initial_connected= input_connected;
            cx.initial_board    = &initial_board;
            cx.rstat            = &rstat;
            cx.live             = &live;
            cx.mode             = g_order_mode;
            cx.k_budget         = k;
            cx.input_breaks     = input_breaks;
            cx.lds_D            = D;
            cx.record_start     = t0;
            cx.deadline         = level_deadline;
            cx.collect          = collect;
            cx.resume           = g_resume ? &rcur : NULL;
            cx.release          = release_k;
            cx.closing          = g_closing_cut;
            cx.layer            = (const int8_t (*)[PUZZLE_SIDE])layer;

            run_search_at_k(&base, &cx, &lsol, &stats, &mres);

            found = collect ? mres.found : (lsol > 0);
            if (found || search_stop_requested(&live)) break;
            if (g_break_mode == BREAK_LDS && D < d_hi) {
                unsigned long long nds =
                    atomic_load_explicit(&live.nodes, memory_order_relaxed);
                #pragma omp critical(stdout_print)
                {
                    printf("[%s] lds k=%d: D=%d exhausted, widening to "
                           "D=%d  t=%.1fs nodes=%.1fM best=%d pieces broken=%d\n",
                           tag, k, D, D + 1,
                           omp_get_wtime() - t0, (double)nds / 1e6,
                           atomic_load_explicit(&rstat.best_total, memory_order_relaxed),
                           rstat.best_broken);
                    fflush(stdout);
                }
            }
        }
        local_solutions = lsol;
        stats_merge(&total_stats, &stats);

        if (found) { timed_out = false; break; }

        /* All mismatch levels share one record deadline.  Once it expires there
         * is no fresh window to spend at a wider k. */
        timed_out = (search_stop_reason(&live) & STOP_TIMEOUT) != 0;
        if (timed_out) break;

        if (k < total_budget) {
            #pragma omp critical(stdout_print)
            {
                printf("[%s] level k=%d %s  t=%.1fs best=%d pieces "
                       "connected=%d broken=%d -> deepening to k=%d\n",
                       tag, k,
                       timed_out ? "timed out" : "exhausted (no completion)",
                       omp_get_wtime() - t0,
                       atomic_load_explicit(&rstat.best_total, memory_order_relaxed),
                       rstat.best_connected, rstat.best_broken, k + 1);
                fflush(stdout);
            }
        }
    }

    stats = total_stats;

    double elapsed = omp_get_wtime() - t0;

    /* --resume: the identifier's path is not this board's -- the row was
     * edited, or written by a build whose search order differs.  Nothing it
     * says can be trusted, so the row goes out exactly as it came in. */
    if (rcur.mismatch) {
        #pragma omp atomic
        g_cnt_resume_mismatch++;
        #pragma omp critical(stdout_print)
        {
            printf("[%s] RESUME MISMATCH: piece %d of the identifier's path "
                   "is not a candidate on this board; copied unsearched.\n",
                   tag, rcur.mismatch_depth + 1);
            fflush(stdout);
        }
        resume_copy_row(config_id_str, field2, resume_id, pos, rot, "resume_mismatch");
        mres_free(&mres);
        return;
    }

    /* Stream this record's best board (a completion when found, else the deepest
     * partial) as one re-feedable line to output.csv.  A resumed record writes
     * this run's best unless the board it carried in is strictly better: on a
     * tie the new board wins, which is how each --early_release run hands out
     * the NEXT released board rather than the first one again. */
    char rsfx[48] = "";
    const Board *written = rstat.best_board;
    if (g_resume) {
        if (resumed) {
            int c_conn = 0, c_brk = 0, c_pcs = 0;
            board_edge_counts(&carried, &c_conn, &c_brk);
            if (c_brk > 0) board_break_stats(&carried, NULL, &c_pcs);
            const int n_tot = atomic_load_explicit(&rstat.best_total, memory_order_relaxed);
            /* schedule: the earlier board wins ties, as within one run. */
            if (sched_mode
                  ? !partial_better(n_tot, rstat.best_connected, rstat.best_broken,
                                    rstat.best_break_pieces,
                                    board_count_placed(&carried), c_conn, c_brk, c_pcs)
                  : partial_better(board_count_placed(&carried), c_conn, c_brk, c_pcs,
                                   n_tot, rstat.best_connected, rstat.best_broken,
                                   rstat.best_break_pieces))
                written = &carried;
        }
        resume_emit(config_id_str, resumed, written, &initial_board, &rcur);
        char from[16], to[16];
        if (resumed) snprintf(from, sizeof(from), "%d%s", rid.n_path, rid.after ? "+" : "");
        else         snprintf(from, sizeof(from), "start");
        if (!rcur.captured || (rcur.out_after && rcur.n_out == 0))
            snprintf(to, sizeof(to), "done");
        else
            snprintf(to, sizeof(to), "%d%s", rcur.n_out, rcur.out_after ? "+" : "");
        snprintf(rsfx, sizeof(rsfx), "  resume %s->%s", from, to);
    } else {
        write_stream_best(written, config_id_str);
    }

    /* -- Determine status.  In collect mode success is mres.found. -- */
    bool any_solution = collect ? mres.found : (local_solutions > 0);
    int stop_reason = search_stop_reason(&live);
    bool limit_reached = (stop_reason & STOP_SOLUTION_LIMIT) != 0;
    timed_out = (stop_reason & STOP_TIMEOUT) != 0;
    const char *status;
    if (timed_out && !limit_reached) {
        if (any_solution) {
            status = "solution_cutoff";
            #pragma omp atomic
            g_cnt_solution_cutoff++;
        } else {
            status = "cutoff";
            #pragma omp atomic
            g_cnt_cutoff++;
        }
    } else if (any_solution) {
        status = "solution";
        #pragma omp atomic
        g_cnt_solution++;
    } else {
        status = "no_solution";
        #pragma omp atomic
        g_cnt_no_solution++;
    }

    /* -- The row's line: the outcome first, then the scores of the row as read
     *    and as written, then where the search got to. -- */
    int fd = first_dead_depth(&stats, n_seq);
    int rstat_best_total = atomic_load_explicit(&rstat.best_total, memory_order_relaxed);
    int n_added_dfs  = rstat_best_total - initial_n_placed;
    int w_conn = 0, w_brk = 0;
    board_edge_counts(written, &w_conn, &w_brk);
    const bool stopped = timed_out && !limit_reached;
    const char *outcome = any_solution ? (release_on() ? "released" : "solved")
                        : !stopped     ? "no_solution"
                        : g_stop       ? "stopped" : "time_limit";
    char extra[160]; size_t xoff = 0; extra[0] = '\0';
    if (any_solution && local_solutions > 1)
        appendf(extra, sizeof(extra), &xoff, "  found=%" PRIu64, local_solutions);
    if (any_solution && release_on())
        appendf(extra, sizeof(extra), &xoff, "  left_open=%d",
                n_seq - search_gate(n_seq, release_k));
    if (!any_solution && !stopped && fd >= 0 && !ratchet_mode && !sched_mode)
        appendf(extra, sizeof(extra), &xoff, "  stuck=(r=%d,c=%d)",
                stats.first_dead_row, stats.first_dead_col);
    appendf(rec_buf, sizeof(rec_buf), &rec_off,
            "[%s] %s%s  t=%.3fs  score %d -> %d%s  pieces %d+%d/%d  open=%d holes=%d  "
            "broken=%d  deepest=(r=%d,c=%d)%s%s\n",
            tag, outcome, any_solution && stopped ? " (time limit)" : "", elapsed,
            csv_board_score(pos, rot), w_conn, stopped && !any_solution ? " (best so far)" : "",
            initial_n_placed, n_added_dfs, NUM_PIECES, n_seq, holes_applied,
            w_brk, rstat.deepest_row, rstat.deepest_col, extra, rsfx);

    if (order_is_side_growth(g_order_mode)) {
        int border = 0, left = 0, right = 0, bottom = 0, top = 0;
        board_border_counts(rstat.best_board, &border, &left, &right, &bottom, &top);
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "  SIDE RESULT: border=%d/%d  left=%d/%d  right=%d/%d  "
                "bottom=%d/%d  top=%d/%d  broken=%d\n",
                border, 4 * (PUZZLE_SIDE - 1),
                left, PUZZLE_SIDE, right, PUZZLE_SIDE,
                bottom, PUZZLE_SIDE, top, PUZZLE_SIDE,
                rstat.best_broken);
    }

    /* -- Verbose: DFS stats -- */
    if (g_verbose) {
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "  DFS visits=%" PRIu64 " piece_tests=%" PRIu64
                " type_rejects=%" PRIu64 " fit_ok=%" PRIu64
                " parity_rejects=%" PRIu64 " fc_rejects=%" PRIu64
                " hall_rejects=%" PRIu64 " recursed=%" PRIu64 "\n",
                TOTAL(visits,       &stats, n_seq),
                TOTAL(piece_tests,  &stats, n_seq),
                TOTAL(type_rejects, &stats, n_seq),
                TOTAL(fit_ok,       &stats, n_seq),
                TOTAL(parity_rejects,&stats,n_seq),
                TOTAL(fc_rejects,   &stats, n_seq),
                TOTAL(hall_rejects, &stats, n_seq),
                TOTAL(recursed,     &stats, n_seq));
        if (g_edge_supply)
            appendf(rec_buf, sizeof(rec_buf), &rec_off,
                    "  edge_supply_rejects=%" PRIu64 "\n",
                    TOTAL(edge_rejects, &stats, n_seq));
        if (g_closing_cut)
            appendf(rec_buf, sizeof(rec_buf), &rec_off,
                    "  closing_rejects=%" PRIu64 "\n",
                    TOTAL(closing_rejects, &stats, n_seq));
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "  Fit rejects: zero_rule=%" PRIu64 " left=%" PRIu64
                " bottom=%" PRIu64 " top=%" PRIu64 " right=%" PRIu64 "\n",
                TOTAL(reject_zero,   &stats, n_seq),
                TOTAL(reject_left,   &stats, n_seq),
                TOTAL(reject_bottom, &stats, n_seq),
                TOTAL(reject_top,    &stats, n_seq),
                TOTAL(reject_right,  &stats, n_seq));
        appendf(rec_buf, sizeof(rec_buf), &rec_off,
                "  max_depth_seq=%d/%d  n_added=%d",
                stats.max_depth_entered, n_seq, n_added_dfs);
        if (order_is_side_growth(g_order_mode))
            appendf(rec_buf, sizeof(rec_buf), &rec_off,
                    "  defer_events=%" PRIu64,
                    TOTAL(dead_nodes, &stats, n_seq));
        appendf(rec_buf, sizeof(rec_buf), &rec_off, "\n");
    }

    #pragma omp critical(stdout_print)
    { fputs(rec_buf, stdout); fflush(stdout); }
    if (example && g_verbose) {
        char title[CONFIG_ID_LEN + 120];
        snprintf(title, sizeof(title), "=== FINAL BOARD [%s]  (the row written: score %d)%s ===",
                 tag, w_conn, g_rotation > 0 ? " (rotated frame)" : "");
        #pragma omp critical(stdout_print)
        { print_board_ascii(stdout, written, title); fflush(stdout); }
    }

    write_status_csv(config_id_str, field2, true, status,
                            n_placed, n_seq, holes_applied, elapsed,
                            local_solutions, &init_issue, &stats, seq, n_seq,
                            rstat_best_total, rstat.best_connected, rstat.best_broken,
                            rstat.deepest_row, rstat.deepest_col, root_deficiency);
    mres_free(&mres);
}

/* -- CSV record store --------------------------------------------------------- */

typedef struct {
    char      config_id[CONFIG_ID_LEN];
    long long sol_id;
    int       pos[NUM_PIECES];
    int       rot[NUM_PIECES];
    char     *resume_id;     /* --resume: the row's identifier, else NULL */
} CsvRecord;

/* -- post-holes duplicate detection ---------------------------------------- */
/*
 * Many Stage-B partials share a common base and differ only in cells that an
 * aggressive --holes file removes; after the holes they are the SAME initial
 * board, and searching the later copies would exactly repeat the earlier
 * search.  Before processing, every record with row index < proc_end (i.e.
 * rows that will be processed PLUS rows skipped because they lie below --start_row,
 * which belong to an earlier block of a split run) is hashed on its
 * post-holes initial board.  Records whose board exactly matches an earlier
 * row are marked as duplicates and skipped with a message naming that row.
 * Hash buckets are confirmed by exact cell-by-cell comparison, so a hash
 * collision can never cause a false skip.  First occurrence in file order is
 * canonical.  Invalid records are never deduplicated (they report as invalid).
 */

typedef struct { uint64_t h; int idx; } RecHash;

static int rechash_cmp(const void *pa, const void *pb) {
    const RecHash *a = pa, *b = pb;
    if (a->h != b->h) return (a->h < b->h) ? -1 : 1;
    return a->idx - b->idx;
}

/* Fills dup_of[i] with the earliest row index whose post-holes board equals
 * row i's (or -1).  Rows [0, n_hash) are hashed; duplicates are only marked
 * for rows >= proc_start (earlier rows are other blocks' work).  Rows with
 * exclude[i] set (NULL: none) take no part at all: under --resume those are
 * the rows carrying an identifier, each its own search state, and the rows
 * --resume_score skips, so a row is never lost as the twin of a skipped one. */
static void build_duplicate_map(const CsvRecord *records, int n_hash,
                                int proc_start, int *dup_of, const bool *exclude) {
    RecHash *rh = xmalloc((size_t)(n_hash > 0 ? n_hash : 1) * sizeof(RecHash));
    int n_valid = 0;
    for (int i = 0; i < n_hash; i++) {
        if (exclude && exclude[i]) continue;
        Board b; int npl = 0, ha = 0; char why[256];
        if (!build_initial_board(records[i].pos, records[i].rot,
                                 &b, &npl, &ha, why, sizeof(why)))
            continue;
        rh[n_valid].h   = board_state_hash(&b);
        rh[n_valid].idx = i;
        n_valid++;
    }
    qsort(rh, (size_t)n_valid, sizeof(RecHash), rechash_cmp);

    int n_dups_in_window = 0;
    for (int s = 0; s < n_valid; ) {
        int e = s;
        while (e < n_valid && rh[e].h == rh[s].h) e++;
        if (e - s > 1) {
            /* Exact confirmation inside the hash bucket: keep one board per
             * distinct representative (usually 1), match later rows against
             * them in file order. */
            int    n_reps  = 0;
            int   *rep_idx = xmalloc((size_t)(e - s) * sizeof(int));
            Board *rep_brd = xmalloc((size_t)(e - s) * sizeof(Board));
            for (int t = s; t < e; t++) {
                Board b; int npl = 0, ha = 0; char why[256];
                if (!build_initial_board(records[rh[t].idx].pos, records[rh[t].idx].rot,
                                         &b, &npl, &ha, why, sizeof(why)))
                    continue;   /* cannot happen: hashed above */
                int match = -1;
                for (int r = 0; r < n_reps; r++)
                    if (board_cells_equal(&b, &rep_brd[r])) { match = r; break; }
                if (match >= 0) {
                    dup_of[rh[t].idx] = rep_idx[match];
                    if (rh[t].idx >= proc_start) n_dups_in_window++;
                } else {
                    rep_idx[n_reps] = rh[t].idx;
                    rep_brd[n_reps] = b;
                    n_reps++;
                }
            }
            free(rep_idx);
            free(rep_brd);
        }
        s = e;
    }
    free(rh);
    printf("[dedup] hashed %d record(s) post-holes (rows 0..%d%s): "
           "%d duplicate(s) in the processing window will be skipped%s\n",
           n_valid, n_hash - 1, exclude ? ", those without a resume identifier" : "",
           n_dups_in_window, g_resume ? " and not written" : "");
    fflush(stdout);
}

/* A row reached after a stop signal: under --resume it is copied unchanged
 * (with its identifier, or none), so the output stays a complete input for
 * the next run; otherwise it is not written. */
static void not_started(const CsvRecord *rec) {
    stop_announce();
    #pragma omp atomic
    g_cnt_not_started++;
    if (g_resume)
        resume_copy_row(rec->config_id, rec->sol_id, rec->resume_id, rec->pos, rec->rot,
                        "not_started");
}

/* Report and account one skipped duplicate (thread-safe).  Under --resume it
 * writes no output row: a row written without an identifier would come back as
 * a fresh search next run, which is the work the duplicate pass exists to save. */
static void report_duplicate(const CsvRecord *rec, int row,
                             const CsvRecord *orig, int orig_row) {
    #pragma omp atomic
    g_records_processed++;
    #pragma omp atomic
    g_cnt_duplicate++;
    char rtag[CONFIG_ID_LEN + 48];
    row_tag(rtag, sizeof(rtag), row + 1, rec->config_id);
    #pragma omp critical(stdout_print)
    {
        printf("[%s] DUPLICATE: initial board after holes is identical "
               "to row %d (%s); skipped%s.\n",
               rtag, orig_row + 1, orig->config_id,
               g_resume ? ", not written" : "");
        fflush(stdout);
    }
    Board b;
    int n_placed = 0, holes_applied = 0;
    int connected = 0, broken = 0;
    char why[256];
    bool valid = build_initial_board(rec->pos, rec->rot, &b, &n_placed,
                                     &holes_applied, why, sizeof(why));
    if (valid) {
        board_edge_counts(&b, &connected, &broken);
        if (!g_resume) write_stream_best(&b, rec->config_id);
    }
    DfsStats st0; stats_init(&st0);
    FeasIssue fi0; memset(&fi0, 0, sizeof(fi0)); fi0.code = FEAS_OK;
    write_status_csv(rec->config_id, rec->sol_id, valid, "duplicate_unsearched",
                            n_placed, valid ? NUM_PIECES - n_placed : 0,
                            holes_applied, 0.0, 0, &fi0, &st0, NULL, 0,
                            n_placed, connected, broken,
                            -1, -1, 0);
}

/* -- Usage -------------------------------------------------------------------- */

static void usage(const char *prog) {
    fprintf(stderr,
            "\nUsage: %s seed.txt completions.csv output.csv [options]\n\n"
            "Arguments:\n"
            "  seed.txt         %d rows of: top right bottom left.\n"
            "  completions.csv  Canonical/Stage-B (514-field) or legacy (515-field) CSV;\n"
            "                   --resume rows are 515-field, field 3 the identifier.\n"
            "  output.csv       One re-feedable best-board row per processed record.\n\n",
            prog, NUM_PIECES);
    fputs(
        "Core options:\n"
        "  --version              Print the exact build tag and exit.\n"
        "  --threads N            OpenMP worker count (default: all available).\n"
        "  --all_for_one          Put every thread on one record's search at a time,\n"
        "                         instead of one record per thread.  Chosen\n"
        "                         automatically when there are no more records than\n"
        "                         threads; use this to force it.\n"
        "  --start_row N          First data-record index (0 based, default 0).\n"
        "  --num_rows N           Number of records to process (default 0 = every\n"
        "                         remaining record from --start_row).\n"
        "  --holes PATH           256 position-indexed 0/1 entries; matrix CSV accepted.\n"
        "  --holes auto           Repair complete boards: open holes around their breaks\n"
        "                         (plus donor pieces that fit them) and refill each under\n"
        "                         the board's breaks minus one; better boards are kept,\n"
        "                         the row is never written worse.  Holes touching <= 3\n"
        "                         breaks get the exhaustive search (a proof when nothing\n"
        "                         gains), larger ones the ratchet; --break_mode forces\n"
        "                         one.  No --breaks; --time_limit is the row's budget.\n"
        "  --hole_cells N         Largest auto hole, donors included (default 40).\n"
        "  --rotate K             Rotate K quarter turns CCW before search (0..3).\n"
        "  --verbose              Detailed statistics per row; draws one example row's\n"
        "                         board before and after its search.\n"
        "  --best_n N             Also retain global top-N pure/mismatch partials.\n"
        "  --status               Write output.csv.status.csv (off by default).\n"
        "  --dedup                Enable exact post-hole duplicate skipping (default).\n"
        "  --no_dedup             Search every selected input row independently.\n\n",
        stderr);
    fputs(
        "Clue pieces (the published Eternity II hints):\n"
        "  --clue_center          Force piece 138 onto the centre clue cell, at its spin.\n"
        "  --clue_corners         Force all four corner clues.  The beamer can only reach\n"
        "                         the two on row 2 and merely reserves the pair on row 13;\n"
        "                         this tool sees the whole board and enforces all four.\n"
        "  --clue_orient N        Which of the four board orientations the clues follow,\n"
        "                         named in the CSV frame (--rotate is applied for you).\n"
        "                         Only consulted for a board carrying no clue at all: a\n"
        "                         board that already holds one has committed to its\n"
        "                         orientation, and this tool fills empty cells rather than\n"
        "                         moving placed ones, so what the board says wins.\n"
        "                         The centre clue settles it alone; the corner clues share\n"
        "                         their cells across orientations and decide only without it.\n"
        "  Clues go on after --rotate, --holes and the duplicate pass, and before the\n"
        "  search: a hole that frees a clue piece therefore makes it placeable.  Any break\n"
        "  they create counts as an input break, so --breaks governs it as usual.  A board\n"
        "  whose clue cell is taken, or whose clue piece is stranded elsewhere, is dropped\n"
        "  with a message and is NOT written to the output.\n"
        "  With --stop_row/--stop_column every clue sits on its own cell, inside the band\n"
        "  or outside it: the cut keeps it there, the band is searched around it and\n"
        "  never spends a clue piece, and each band line carries the clues for\n"
        "  E555_finalizer.  --with_clue_regions puts every clue cell inside the band.\n\n",
        stderr);
    fputs(
        "Search order and pruning:\n"
        "  --order MODE           mrv (default), rowmajor, colmajor, snake, spiral,\n"
        "                         centerout, spiralout, frontier, 2sides, 4sides.\n"
        "                         frontier: layers by distance to the placed pieces;\n"
        "                         fewest fits within the innermost unfinished layer, so\n"
        "                         it grows outward from them (--early_release R,C: after\n"
        "                         that cell's layer).\n"
        "                         mrv picks the most-constrained cell (fail-first);\n"
        "                         static orders land on cells with no exact fit far\n"
        "                         more often once breaks are allowed.\n"
        "                         2sides: exact left/right layers, one cell from each\n"
        "                         side of every row before moving inward.\n"
        "                         4sides: exact left/right/bottom/top ring layers.\n"
        "                         Side modes defer dead cells and optimize a large\n"
        "                         zero-mismatch partial; they require --breaks 0.\n"
        "  --reverse              Reverse the --order traversal: rowmajor right-to-left,\n"
        "                         colmajor top-to-bottom, spiral/centerout/spiralout\n"
        "                         opposite chirality (border-first preserved); mrv uses\n"
        "                         a column-major tie-break instead of row-major.  No\n"
        "                         effect on 2sides/4sides.\n"
        "  --frame_last           Search the frame (rows and columns 0 and 15) last: no\n"
        "                         frame cell is chosen while an inner cell is open; the\n"
        "                         order within each part is unchanged.  With N the open\n"
        "                         frame cells, --early_release N stops at the first\n"
        "                         board that places every inner cell.\n"
        "  --jump                 Best-partial mode: skip a dead cell and continue.\n"
        "  --hall MODE            off, root (default), adaptive, or always.\n"
        "  --no_hall              Alias for --hall off.\n"
        "  --no_colour_count      Skip the colour/type count at the root and after each\n"
        "                         placement (the no-exact-fit cut stays): for regions\n"
        "                         whose last cells will take breaks anyway.\n"
        "  --edge_supply          Cut a path once the open frame cells facing placed\n"
        "                         pieces need more breaks than are left: per colour,\n"
        "                         more of them demand it than unused edge pieces carry\n"
        "                         it on their inner face.  Not with --jump,\n"
        "                         2sides/4sides or the greedy dives.\n"
        "  --closing_cut          Cut a path once the open cells must take more breaks than\n"
        "                         are left, each cell given a different unused piece for\n"
        "                         the fewest breaks.  For --break_mode any (fastest) or\n"
        "                         lds, and the exhaustive searches of --holes auto: the\n"
        "                         same fewest breaks, much sooner.\n"
        "  --hall_stride N        Adaptive Hall period in placements (default 8; 0=off).\n"
        "  --hall_min N           Adaptive Hall always-on threshold (default 32 cells).\n\n",
        stderr);
    fputs(
        "Mismatch search:\n"
        "  --breaks K             Absolute completed-board broken-edge ceiling (0..480).\n"
        "                         0 = exact search.  In stuck mode every dive completes\n"
        "                         regardless, so K only filters what counts as a result.\n"
        "  --break_mode MODE      stuck (default), any, lds, ratchet or schedule.\n"
        "                         stuck: greedy dives, no backtracking, always completes.\n"
        "                           Fast triage for ranking partials; proves nothing.\n"
        "                         any/lds: exhaustive, iterative deepening.  An exhausted\n"
        "                           level proves no completion exists at that break count.\n"
        "                         ratchet: the exact search until stuck, then every\n"
        "                           candidate at the stuck cell (cheapest break first)\n"
        "                           gets its own exact search, scored by dives (see\n"
        "                           --ratchet_rollouts); the best is kept and the next\n"
        "                           break goes where it is stuck.  Breaks are\n"
        "                           never revisited; proves nothing.  The default (and\n"
        "                           only mode) for 2sides/4sides with --breaks > 0.\n"
        "                         schedule: the record solvers' endgame, set from each\n"
        "                           board: a depth-first search whose K breaks unlock\n"
        "                           one by one over the first 70%% of the open cells;\n"
        "                           each completion lowers the\n"
        "                           ceiling to its breaks minus one.  16 restarts per\n"
        "                           record, bounded by nodes (no default time limit),\n"
        "                           order rowmajor unless given; works with --resume.\n"
        "  --ratchet_nodes N      Cap each exact search of the ratchet at N nodes\n"
        "                         (default 0: each runs until exhausted).  Under\n"
        "                         2sides/4sides, or on a wide open region, the first\n"
        "                         may not finish within --time_limit: use 1000000 for\n"
        "                         the side sweeps, 10000000 for open regions.  A node\n"
        "                         count, not a time, so the committed boards do not\n"
        "                         depend on --threads (unless --time_limit ends it).\n"
        "  --ratchet_rollouts R   Greedy dives from each candidate's continuation; the\n"
        "                         ratchet keeps the one whose dives complete with the\n"
        "                         fewest breaks, then the deepest (default 32; 0 =\n"
        "                         the deepest).  A dive completion within --breaks is\n"
        "                         a finished board.  Seeded from the board: every run\n"
        "                         commits the same.\n"
        "  --restarts N           Independent randomized dives per record (default\n"
        "                         50000).  Dives are sub-millisecond; millions are fine.\n"
        "                         schedule: searches per record (default 16).\n"
        "  --no_lcv               Turn off value ordering in the dives (also the ratchet's\n"
        "                         rollouts).  On by default: about twice the cost per\n"
        "                         dive, and still better at equal time.\n"
        "  --lds_max N            With --break_mode lds, cap voluntary mismatch\n"
        "                         placements per root-to-leaf path.  Forced repairs\n"
        "                         at cells with no exact fit do not consume this count.\n"
        "  --time_limit SEC       Total wall-clock budget per input record; 0=unlimited.\n"
        "                         Unset: unlimited for exact search and schedule, 30 s\n"
        "                         for the other mismatch modes.\n\n"
        "  --max_emitted N        Stop after N completions per record (default 1; 0=all).\n"
        "                         Ignored in stuck mode (--restarts governs).\n"
        "                         Use --max_emitted 0 to enumerate every completion.\n"
        "  --early_release N      Stop at the first break-free board with only N of the\n"
        "                         searched cells still empty, and report it as the\n"
        "                         solution (default 0 = search to the end).  The open\n"
        "                         cells are the last N of --order, so --reverse moves\n"
        "                         them: rowmajor N=16 leaves the top row, spiralout\n"
        "                         N=60 the border ring, centerout a disc (not a ring);\n"
        "                         mrv leaves whichever N cells remain.  The search above\n"
        "                         is unchanged: the open cells still count in every\n"
        "                         completion prune.  One board per record.\n"
        "  --early_release R,C    The same, released right after the search places the\n"
        "                         cell at row R, column C (0-based, CSV frame): each\n"
        "                         record's N is the number of its searched cells after\n"
        "                         that cell in --order.  spiralout --reverse 14,14 (or\n"
        "                         spiralout 14,1) leaves the border ring.  Needs a static\n"
        "                         order (not mrv); a board where the cell is not open is\n"
        "                         reported and not written.\n"
        "                         Requires --breaks 0; refused with 2sides/4sides,\n"
        "                         --jump and --stop_row/--stop_column.  Exact search\n"
        "                         has no default time limit: set --time_limit for big\n"
        "                         batches.\n\n"
        "Resume (split one exact search over many short runs):\n"
        "  --resume               Every output row carries a resume identifier (field 3)\n"
        "                         saying where its search stopped, or that it finished.\n"
        "                         Feed the file back with --resume and the same --order,\n"
        "                         --reverse, --rotate and --early_release, and each\n"
        "                         search goes on from there: after a released board, the\n"
        "                         next run releases the next one.  Rows without an\n"
        "                         identifier start fresh; --holes and the clues apply to\n"
        "                         them only, and those identical after --holes to an\n"
        "                         earlier row are skipped and not written.  One thread\n"
        "                         per record.  Needs --breaks 0 and --max_emitted 1;\n"
        "                         refused with 2sides/4sides, --jump, --stop_row/\n"
        "                         --stop_column and --all_for_one.  Without --resume an\n"
        "                         identifier row is searched as a plain board.\n"
        "  --resume_score S       With --resume: skip every row whose board scores below\n"
        "                         S (matched edges); it is not written.  Each run ends\n"
        "                         with the median score written and the S that keeps\n"
        "                         the rows at or above it (about half).  Rows already\n"
        "                         done are not written again: their file keeps them.\n"
        "  SIGINT/SIGTERM         The running searches stop and are written (resumable\n"
        "                         under --resume); rows not started are copied unchanged\n"
        "                         under --resume, else not written.  A second signal kills.\n\n"
        "Stop band (emit partials for the finalizer):\n"
        "  --stop_row N           Search ONLY rows 0..N and emit every way to fill\n"
        "                         them, as the beamer's --stop_row does.  Cells above\n"
        "                         the band are cleared first (their pieces return to\n"
        "                         the pool) and written unplaced, so each line feeds\n"
        "                         E555_finalizer --finalize_from N directly.\n"
        "  --stop_column N        The same over columns 0..N.\n"
        "                         --reverse anchors either band at the far side\n"
        "                         instead (rows 15-N..15, columns 15-N..15) as well as\n"
        "                         flipping static traversal.  A band completion IS the\n"
        "                         solution here, so --max_emitted caps how many are\n"
        "                         emitted -- it defaults to 1, use --max_emitted 0 to\n"
        "                         enumerate.  Requires --breaks 0 and --jump off.\n"
        "  --with_frame           Widen the band to rows 0..N PLUS all 60 outer frame\n"
        "                         cells, so a fixed border survives the cut instead of\n"
        "                         being cleared with everything else outside the band.\n"
        "                         Frame cells the input leaves unplaced are SEARCHED,\n"
        "                         so the border is completed as part of the band, and a\n"
        "                         band only counts once its frame closes.  The frame\n"
        "                         pieces are committed and stay out of the pool, so the\n"
        "                         rows have that many fewer pieces to draw on.  Every\n"
        "                         emitted band then carries all 60 border cells, which\n"
        "                         is what E555_finalizer needs to run its fixed-sides\n"
        "                         mode rather than falling back to --free_edges.\n"
        "                         Requires --stop_row or --stop_column.\n"
        "  --with_clue_regions    Widen the band by the five 2x2 clue blocks (20 cells):\n"
        "                         the centre, rows 7-8 x cols 7-8, and the inner corners,\n"
        "                         rows 1-2 and 13-14 x cols 1-2 and 13-14.  As with\n"
        "                         --with_frame, held block cells survive the cut, missing\n"
        "                         ones are searched, and a band counts once they close,\n"
        "                         ready for E555_finalizer --freeze_clues.  With\n"
        "                         --with_frame on a top-open board it completes the\n"
        "                         border and the two top corner blocks.  Requires\n"
        "                         --stop_row or --stop_column.\n\n"
        "Auxiliary output:\n"
        "  output.csv.status.csv          Per-record diagnostics, with --status.\n"
        "  output.csv.checkpoint.csv      Crash recovery; removed on clean completion.\n"
        "  output.csv.stop_row<N>.csv     Every completed band, with --stop_row\n"
        "                                 (stop_col<N> for columns, _rev when reversed).\n"
        "  output.csv.best_pure.csv       With --best_n.\n"
        "  output.csv.best_mismatch.csv   With --best_n.\n\n",
        stderr);
}

/* -- Best-N partial boards CSV (one track) ------------------------------------ */

/*
 * Write one best-partial track.  Data-row layout is intentionally identical to
 * output.csv (the canonical config_id,score,pos[256],rot[256] row) so the file
 * can be fed straight back in.  The rank and per-rank metrics stay in
 * stdout/header comments rather than data columns to preserve that contract.
 */
static void write_partials_track(const char *path, const char *kind,
                                  const BestPartial *track, int count) {
    if (count == 0) return;

    FILE *f = fopen(path, "w");
    if (!f) fatal("cannot create %s: %s", path, strerror(errno));
    fprintf(f, "# E555 backtracker -- best %s partial boards (original frame)\n", kind);
    fprintf(f, "# fields: config_id,score,pos_0,...,pos_255,rot_0,...,rot_255\n");
    fprintf(f, "# per-rank pieces/connected/broken/break_pieces are listed on stdout at write time\n");
    if (ferror(f)) fatal("cannot write header to %s", path);

    printf("\n  Best %s partial boards -> %s\n", kind, path);
    printf("  %-5s  %-22s  %-10s  %-14s  %-10s  %-8s  %-12s  %s\n",
           "rank", "config_id", "row", "pieces(tot/add)", "connected", "broken", "break_pieces", "deepest");

    for (int k = 0; k < count; k++) {
        const BestPartial *bp = &track[k];

        Board orig;
        const Board *out_b;
        if (g_rotation > 0) {
            inverse_rotation_k(&orig, (const Board *)&bp->board, g_rotation);
            out_b = &orig;
        } else {
            out_b = (const Board *)&bp->board;
        }

        int pos[NUM_PIECES], rot_arr[NUM_PIECES];
        board_to_pos_rot(out_b, pos, rot_arr);

        char buf[CSV_BUF_BYTES]; size_t off = 0;
        appendf(buf, sizeof(buf), &off, "%s,%d", bp->record_id, bp->n_connected);
        for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", pos[i]);
        for (int i = 0; i < NUM_PIECES; i++) appendf(buf, sizeof(buf), &off, ",%d", rot_arr[i]);
        appendf(buf, sizeof(buf), &off, "\n");
        checked_fwrite(buf, 1, off, f, path);

        printf("  %-5d  %-22s  %-10lld  %5d/%-8d  %-10d  %-8d  %-12d  (r=%d,c=%d)\n",
               k + 1, bp->record_id, bp->row_num,
               bp->n_total, bp->n_added, bp->n_connected, bp->n_broken,
               bp->n_break_pieces, bp->deepest_row, bp->deepest_col);
    }

    checked_fclose(f, path);
    printf("  %d %s board(s) written.\n", count, kind);
    fflush(stdout);
}

/* -- Main --------------------------------------------------------------------- */

int main(int argc, char **argv) {
    if (argc == 2 &&
        (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        printf("E555 backtracker build %s\n", E555_BUILD_TAG);
        return EXIT_SUCCESS;
    }
    if (argc < 4) { usage(argv[0]); return EXIT_FAILURE; }

    const char *seed_path  = argv[1];
    const char *csv_path   = argv[2];
    const char *out_path   = argv[3];
    const char *holes_path = NULL;
    for (int i = 4; i < argc; i++) {
        if (strcmp(argv[i], "--print_cmd") == 0) {
            g_print_cmd = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            g_verbose = true;
        } else if (strcmp(argv[i], "--threads") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v <= 0 || v > INT_MAX)
                fatal("--threads expects a positive integer, got '%s'", argv[i]);
            g_nthreads = (int)v;
        } else if (strcmp(argv[i], "--all_for_one") == 0) {
            g_parallel_mode = PAR_SEARCH;
        } else if (strcmp(argv[i], "--reverse") == 0) {
            g_reverse = true;
        } else if (strcmp(argv[i], "--frame_last") == 0) {
            g_frame_last = true;
        } else if (strcmp(argv[i], "--jump") == 0) {
            g_jump = true;
        } else if (strcmp(argv[i], "--restarts") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long long v = strtoll(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 1)
                fatal("--restarts expects a positive integer, got '%s'", argv[i]);
            g_stuck_restarts = v;
            g_restarts_given = true;
        } else if (strcmp(argv[i], "--no_lcv") == 0) {
            g_lcv = false;
        } else if (strcmp(argv[i], "--start_row") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long long v = strtoll(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0)
                fatal("--start_row expects a non-negative integer (0-based record index), got '%s'", argv[i]);
            g_row_start = v;
        } else if (strcmp(argv[i], "--num_rows") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long long v = strtoll(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0)
                fatal("--num_rows expects a non-negative integer (0 = every remaining record), got '%s'", argv[i]);
            g_count = v;
        } else if (strcmp(argv[i], "--holes") == 0 && i+1 < argc) {
            holes_path = argv[++i];
            g_holes_auto = strcmp(holes_path, "auto") == 0;
        } else if (strcmp(argv[i], "--hole_cells") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 2 || v > NUM_PIECES)
                fatal("--hole_cells expects a cell count in [2,%d], got '%s'",
                      NUM_PIECES, argv[i]);
            g_hole_cells = (int)v;
        } else if (strcmp(argv[i], "--best_n") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v <= 0 || v > INT_MAX)
                fatal("--best_n expects a positive integer, got '%s'", argv[i]);
            g_best_output = (int)v;
        } else if (strcmp(argv[i], "--dedup") == 0) {
            g_dedup = true;
        } else if (strcmp(argv[i], "--no_dedup") == 0) {
            g_dedup = false;
        } else if (strcmp(argv[i], "--status") == 0) {
            g_write_status = true;
        } else if (strcmp(argv[i], "--clue_center") == 0) {
            g_clue_mask |= CLUE_CENTER;
        } else if (strcmp(argv[i], "--clue_corners") == 0) {
            g_clue_mask |= CLUE_CORNERS;
        } else if (strcmp(argv[i], "--clue_orient") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > 3)
                fatal("--clue_orient expects 0, 1, 2, or 3; got '%s'", argv[i]);
            g_clue_orient = (int)v;
        } else if (strcmp(argv[i], "--rotate") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > 3)
                fatal("--rotate expects 0, 1, 2, or 3; got '%s'", argv[i]);
            g_rotation = (int)v;
        } else if (strcmp(argv[i], "--stop_row") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > PUZZLE_SIDE - 1)
                fatal("--stop_row expects an integer in [0,%d], got '%s'",
                      PUZZLE_SIDE - 1, argv[i]);
            if (g_stop_active)
                fatal("--stop_row and --stop_column are mutually exclusive");
            g_stop_n = (int)v; g_stop_isrow = true; g_stop_active = true;
        } else if (strcmp(argv[i], "--stop_column") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > PUZZLE_SIDE - 1)
                fatal("--stop_column expects an integer in [0,%d], got '%s'",
                      PUZZLE_SIDE - 1, argv[i]);
            if (g_stop_active)
                fatal("--stop_row and --stop_column are mutually exclusive");
            g_stop_n = (int)v; g_stop_isrow = false; g_stop_active = true;
        } else if (strcmp(argv[i], "--with_frame") == 0) {
            g_with_frame = true;
        } else if (strcmp(argv[i], "--with_clue_regions") == 0) {
            g_with_clue_regions = true;
        } else if (strcmp(argv[i], "--breaks") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            /* 480 = 2*16*15 internal edges on the board (theoretical maximum). */
            if (errno || end == argv[i] || *end || v < 0 || v > 480)
                fatal("--breaks expects an integer in [0,480], got '%s'", argv[i]);
            g_max_mismatch = (int)v;
            g_breaks_given = true;
        } else if (strcmp(argv[i], "--time_limit") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            double v = strtod(argv[++i], &end);
            if (errno || end == argv[i] || *end || v < 0.0)
                fatal("--time_limit expects a non-negative number of seconds, got '%s'", argv[i]);
            g_time_limit_sec = v;
        } else if (strcmp(argv[i], "--max_emitted") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            const char *arg = argv[++i];
            if (arg[0] == '-')
                fatal("--max_emitted expects a non-negative integer, got '%s'", arg);
            unsigned long long v = strtoull(arg, &end, 10);
            if (errno || end == arg || *end)
                fatal("--max_emitted expects a non-negative integer, got '%s'", arg);
            g_solution_limit = (uint64_t)v;
        } else if (strcmp(argv[i], "--early_release") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            const char *a = argv[++i];
            long v = strtol(a, &end, 10);
            if (!errno && end != a && *end == ',') {        /* R,C: a cell */
                char *e2 = NULL;
                long c = strtol(end + 1, &e2, 10);
                if (errno || e2 == end + 1 || *e2 || v < 0 || v >= PUZZLE_SIDE ||
                    c < 0 || c >= PUZZLE_SIDE)
                    fatal("--early_release R,C expects a row and a column in [0,%d], "
                          "got '%s'", PUZZLE_SIDE - 1, a);
                g_release_row = (int)v; g_release_col = (int)c; g_early_release = 0;
            } else {
                if (errno || end == a || *end || v < 0 || v > NUM_PIECES)
                    fatal("--early_release expects an integer in [0,%d] or a cell R,C, "
                          "got '%s'", NUM_PIECES, a);
                g_early_release = (int)v; g_release_row = g_release_col = -1;
            }
        } else if (strcmp(argv[i], "--resume") == 0) {
            g_resume = true;
        } else if (strcmp(argv[i], "--resume_score") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > MAX_SCORE)
                fatal("--resume_score expects an integer in [0,%d], got '%s'",
                      MAX_SCORE, argv[i]);
            g_resume_score = (int)v;
        } else if (strcmp(argv[i], "--order") == 0 && i+1 < argc) {
            const char *m = argv[++i];
            int o = order_from_name(m);
            if (o < 0)
                fatal("--order expects mrv|rowmajor|colmajor|snake|spiral|centerout|spiralout|frontier|2sides|4sides, got '%s'", m);
            g_order_mode = (OrderMode)o;
            g_order_given = true;
        } else if (strcmp(argv[i], "--break_mode") == 0 && i+1 < argc) {
            const char *m = argv[++i];
            if      (!strcmp(m, "stuck")) g_break_mode = BREAK_STUCK;
            else if (!strcmp(m, "any"))   g_break_mode = BREAK_ANY;
            else if (!strcmp(m, "lds"))   g_break_mode = BREAK_LDS;
            else if (!strcmp(m, "ratchet")) g_break_mode = BREAK_RATCHET;
            else if (!strcmp(m, "schedule")) g_break_mode = BREAK_SCHEDULE;
            else fatal("--break_mode expects stuck|any|lds|ratchet|schedule, got '%s'", m);
            g_break_mode_given = true;
        } else if (strcmp(argv[i], "--ratchet_nodes") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            unsigned long long v = strtoull(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || argv[i][0] == '-')
                fatal("--ratchet_nodes expects a node count (0 = until exhausted), got '%s'",
                      argv[i]);
            g_ratchet_nodes = v;
        } else if (strcmp(argv[i], "--ratchet_rollouts") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > 10000000)
                fatal("--ratchet_rollouts expects a dive count in [0,10000000] "
                      "(0 = commit the deepest), got '%s'", argv[i]);
            g_ratchet_rollouts = (int)v;
        } else if (strcmp(argv[i], "--lds_max") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > 480)
                fatal("--lds_max expects an integer in [0,480], got '%s'", argv[i]);
            g_lds_max = (int)v;
        } else if (strcmp(argv[i], "--hall") == 0 && i+1 < argc) {
            const char *m = argv[++i];
            if      (!strcmp(m, "off"))      g_hall_mode = HALL_OFF;
            else if (!strcmp(m, "root"))     g_hall_mode = HALL_ROOT;
            else if (!strcmp(m, "adaptive")) g_hall_mode = HALL_ADAPTIVE;
            else if (!strcmp(m, "always"))   g_hall_mode = HALL_ALWAYS;
            else fatal("--hall expects off|root|adaptive|always, got '%s'", m);
        } else if (strcmp(argv[i], "--no_colour_count") == 0) {
            g_colour_count = false;
        } else if (strcmp(argv[i], "--edge_supply") == 0) {
            g_edge_supply = true;
        } else if (strcmp(argv[i], "--closing_cut") == 0) {
            g_closing_cut = true;
        } else if (strcmp(argv[i], "--no_hall") == 0) {
            g_hall_mode = HALL_OFF;
        } else if (strcmp(argv[i], "--hall_stride") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > MAX_SEQ_LEN)
                fatal("--hall_stride expects an integer in [0,%d], got '%s'", MAX_SEQ_LEN, argv[i]);
            g_hall_stride = (int)v;
        } else if (strcmp(argv[i], "--hall_min") == 0 && i+1 < argc) {
            char *end = NULL; errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 0 || v > MAX_SEQ_LEN)
                fatal("--hall_min expects an integer in [0,%d], got '%s'", MAX_SEQ_LEN, argv[i]);
            g_hall_small = (int)v;
        } else {
            fprintf(stderr, "Unknown option: %s\n\n", argv[i]);
            usage(argv[0]); return EXIT_FAILURE;
        }
    }

    /* --break_mode schedule: everything but --breaks K is automatic. */
    if (g_break_mode == BREAK_SCHEDULE) {
        if (g_holes_auto)
            fatal("--holes auto picks its own engine per hole: --break_mode schedule "
                  "does not apply there");
        if (g_max_mismatch <= 0)
            fatal("--break_mode schedule needs --breaks K > 0: the ceiling its schedule "
                  "unlocks one break at a time");
        if (g_jump)
            fatal("--break_mode schedule fills every cell: --jump does not apply");
        if (order_is_side_growth(g_order_mode))
            fatal("--break_mode schedule does not apply to --order %s",
                  order_name(g_order_mode));
        if (g_solution_limit != 1)
            fatal("--break_mode schedule writes the best board of each row and searches "
                  "on after every completion: --max_emitted must be 1, got %" PRIu64,
                  g_solution_limit);
        if (!g_order_given) g_order_mode = ORD_ROWMAJOR;
        if (g_restarts_given) {
            if (g_stuck_restarts > 1000000)
                fatal("--break_mode schedule: --restarts is at most 1000000, got %lld",
                      (long long)g_stuck_restarts);
            g_sched_restarts = (int)g_stuck_restarts;
        }
        const char *iso = getenv("E555_SCHED_ISOLATED");
        if (iso && *iso && strcmp(iso, "0") != 0) g_sched_isolated = true;
        const char *sp = getenv("E555_SCHED_SPREAD");
        if (sp && *sp) {
            char *end = NULL; errno = 0;
            double v = strtod(sp, &end);
            if (errno || end == sp || *end || !(v > 0.0) || v > 1.0)
                fatal("E555_SCHED_SPREAD expects a number in (0,1], got '%s'", sp);
            g_sched_spread_milli = (int)(v * 1000.0 + 0.5);
        }
    }

    /* --holes auto repairs complete boards and writes one board per row; each
     * board's ceiling is its own break count minus one.  Everything that would
     * set another ceiling, write other boards or search elsewhere is refused. */
    if (g_holes_auto) {
        if (g_breaks_given)
            fatal("--holes auto sets each board's ceiling to its own breaks minus one: "
                  "drop --breaks");
        if (g_break_mode_given && g_break_mode == BREAK_STUCK)
            fatal("--holes auto refills each hole by an exact search or the ratchet: "
                  "--break_mode stuck does not apply (lds, any or ratchet do)");
        if (order_is_side_growth(g_order_mode))
            fatal("--holes auto does not apply to --order %s: side growth sweeps from the "
                  "sides, not around a hole", order_name(g_order_mode));
        if (g_jump)
            fatal("--holes auto needs --jump off: every hole is refilled completely");
        if (g_stop_active)
            fatal("--holes auto cannot be combined with --stop_%s: it writes whole boards",
                  g_stop_isrow ? "row" : "column");
        if (release_on())
            fatal("--holes auto cannot be combined with --early_release: every hole is "
                  "refilled completely");
        if (g_resume)
            fatal("--holes auto cannot be combined with --resume: a row is many searches");
        if (g_best_output > 0)
            fatal("--holes auto writes the best complete board of each row: --best_n "
                  "does not apply");
        if (g_solution_limit != 1)
            fatal("--holes auto stops each search at its first better board: --max_emitted "
                  "must be 1, got %" PRIu64, g_solution_limit);
        /* Not given: the exhaustive search for small holes, the ratchet for the
         * others (hole_uses_ratchet()). */
        if (!g_break_mode_given) g_break_mode = BREAK_LDS;
    } else if (g_hole_cells != HOLE_CELLS_DEFAULT) {
        fprintf(stderr, "[warn] --hole_cells has no effect without --holes auto.\n");
    }

    /* A stop band exists to feed the finalizer, which structurally validates
     * every color match inside its locked region -- so a band carrying a broken
     * edge would be rejected there rather than here, silently, one stage later.
     * Requiring exactness up front turns that into an argument error.  --jump is
     * refused for a different reason: it skips a dead cell and keeps going, so
     * the band would never be complete and the run could only ever emit nothing. */
    if (g_stop_active) {
        if (g_max_mismatch != 0)
            fatal("--stop_%s requires --breaks 0: an emitted band must be "
                  "exactly matched or the finalizer will reject it",
                  g_stop_isrow ? "row" : "column");
        if (g_jump)
            fatal("--stop_%s requires --jump off: jumping leaves dead cells empty, "
                  "so the band can never complete", g_stop_isrow ? "row" : "column");
        /* The clue flags combine with a band: every enabled clue sits on its own
         * cell, inside the band or outside it (build_initial_board keeps it there,
         * clue_apply places the missing ones), so the band is cut around the clues
         * and never spends one, and the band line carries them for the finalizer,
         * which reads the orientation off them.  With --with_clue_regions every
         * clue cell is inside the band. */
    } else if (g_with_frame || g_with_clue_regions) {
        fatal("%s widens a stop band, so it needs one: add --stop_row N "
              "or --stop_column N", g_with_frame ? "--with_frame" : "--with_clue_regions");
    }

    if (g_clue_orient >= 0 && !g_clue_mask)
        fatal("--clue_orient only means something with --clue_center and/or "
              "--clue_corners: on its own there is no clue to orient");
    if (g_clue_mask) clue_selfcheck();

    /* Literal side-growth orders use exact placements only.  They have their
     * own dead-cell deferral semantics, so the generic --jump switch remains
     * off and a mismatch budget is not meaningful. */
    if (g_order_mode == ORD_2SIDES || g_order_mode == ORD_4SIDES) {
        if (g_jump)
            fatal("--order %s requires --jump off", order_name(g_order_mode));
        /* With breaks, side growth spends them through the ratchet: it grows
         * exactly until stuck and breaks where it is stuck, as the sweep goes. */
        if (g_max_mismatch != 0 && !g_break_mode_given)
            g_break_mode = BREAK_RATCHET;
        if (g_max_mismatch != 0 && g_break_mode != BREAK_RATCHET)
            fatal("--order %s with --breaks > 0 requires --break_mode ratchet "
                  "(the default there)", order_name(g_order_mode));
        /* Side growth maximizes an exact partial.  Hall/color/FC completion
         * proofs are intentionally irrelevant here and must never stop the
         * sweep, even when the caller supplied --hall adaptive/always. */
        g_hall_mode = HALL_OFF;
    }

    /* A released board is the exact search's state N cells before the end, so
     * everything that makes "N cells before the end" mean something else is
     * refused rather than reinterpreted. */
    if (release_on()) {
        if (order_is_side_growth(g_order_mode))
            fatal("--early_release does not apply to --order %s: side growth defers "
                  "dead cells and has no fixed end to count back from",
                  order_name(g_order_mode));
        if (g_max_mismatch != 0)
            fatal("--early_release requires --breaks 0: a released board is the "
                  "exact search's, with no broken edge");
        if (g_jump)
            fatal("--early_release requires --jump off: a jumped cell stays empty, "
                  "so the cells left open would no longer be the last N");
        if (g_stop_active)
            fatal("--early_release cannot be combined with --stop_%s: a band is "
                  "already its own end point", g_stop_isrow ? "row" : "column");
        /* output.csv holds one board per record, so searching on for more
         * releases would only count boards that are never written. */
        if (g_solution_limit != 1)
            fatal("--early_release writes one board per record: --max_emitted must "
                  "be 1, got %" PRIu64, g_solution_limit);
        /* mrv picks its next cell from the board as it stands, so a named cell
         * has no fixed place in the order to count back from. */
        if (g_release_row >= 0 && g_order_mode == ORD_MRV)
            fatal("--early_release R,C needs a static --order: under mrv the cell "
                  "order changes as the search runs, so the cell has no fixed place");
    }
    if (g_closing_cut) {
        if (g_break_mode != BREAK_ANY && g_break_mode != BREAK_LDS)
            fatal("--closing_cut needs --break_mode any or lds, or --holes auto");
        if (order_uses_soft_completion(g_order_mode) || g_stop_active || release_on() || g_resume)
            fatal("--closing_cut searches for whole boards: not with --jump, 2sides/4sides, "
                  "a stop band, --early_release or --resume");
    }
    if (g_edge_supply && (order_uses_soft_completion(g_order_mode) ||
                          (g_break_mode == BREAK_STUCK && g_max_mismatch > 0)))
        fatal("--edge_supply is a completion cut of the backtracking search: --jump, "
              "2sides/4sides and the greedy dives run no completion cuts");
    if (g_frame_last) {
        if (g_break_mode == BREAK_STUCK && g_max_mismatch > 0)
            fatal("--frame_last orders the backtracking search; the greedy dives "
                  "(--break_mode stuck with --breaks > 0) choose their cells themselves");
    }
    /* --resume continues ONE serial exact DFS per record from a recorded path.
     * Everything that would make that path mean something else, or would split
     * the record across threads, is refused rather than reinterpreted. */
    if (g_resume_score >= 0 && !g_resume)
        fatal("--resume_score selects which rows --resume continues: add --resume");
    if (g_resume) {
        if (g_solution_limit != 1)
            fatal("--resume needs --max_emitted 1, got %" PRIu64 ": a run stops at its "
                  "first board so the next one can start right after it, and other "
                  "boards would never be written", g_solution_limit);
        if (g_max_mismatch != 0 && g_break_mode != BREAK_SCHEDULE)
            fatal("--resume needs --breaks 0 (or --break_mode schedule): it continues "
                  "the exact search, whose candidates are the exact fits only");
        if (g_jump)
            fatal("--resume needs --jump off: a jumped cell is not on the recorded path");
        if (order_is_side_growth(g_order_mode))
            fatal("--resume does not apply to --order %s: side growth has its own "
                  "search engine", order_name(g_order_mode));
        if (g_stop_active)
            fatal("--resume cannot be combined with --stop_%s: a band enumeration "
                  "writes its bands elsewhere", g_stop_isrow ? "row" : "column");
        if (g_parallel_mode == PAR_SEARCH)
            fatal("--resume searches each record on one thread, so --all_for_one "
                  "cannot be honoured");
    }
    {
        const char *nb = getenv("E555_BT_NODE_BUDGET");
        if (nb && *nb) {
            char *end = NULL; errno = 0;
            g_test_node_budget = strtoull(nb, &end, 10);
            if (errno || end == nb || *end)
                fatal("E555_BT_NODE_BUDGET expects a node count, got '%s'", nb);
        }
    }
    /* The output is truncated before the input is read, so the same file would
     * be emptied first.  A resume loop invites exactly that mistake. */
    if (strcmp(csv_path, "-") != 0) {
        struct stat si, so;
        if (stat(csv_path, &si) == 0 && stat(out_path, &so) == 0 &&
            si.st_dev == so.st_dev && si.st_ino == so.st_ino)
            fatal("the input CSV and the output are the same file (%s): the output is "
                  "emptied before the input is read; write to another file", out_path);
    }
    if (g_lds_max >= 0 && g_break_mode != BREAK_LDS && g_break_mode != BREAK_SCHEDULE)
        fprintf(stderr, "[warn] --lds_max has no effect unless --break_mode lds or schedule "
                        "is selected.\n");
    /* --holes auto without --break_mode runs the ratchet on the larger holes. */
    const bool ratchet_runs = g_break_mode == BREAK_RATCHET ||
                              (g_holes_auto && !g_break_mode_given);
    if (g_ratchet_nodes != RATCHET_NODES_DEFAULT && !ratchet_runs)
        fprintf(stderr, "[warn] --ratchet_nodes has no effect unless --break_mode ratchet "
                        "is selected.\n");
    if (g_ratchet_rollouts != RATCHET_ROLLOUTS_DEFAULT && !ratchet_runs)
        fprintf(stderr, "[warn] --ratchet_rollouts has no effect unless --break_mode ratchet "
                        "is selected.\n");
    if (g_break_mode == BREAK_RATCHET && g_max_mismatch > 0 && g_jump)
        fatal("--break_mode ratchet breaks where the exact search is stuck; --jump would "
              "skip that cell instead");

    /* mrv is the default order: in the breaking DFS engines a static order
     * lands on cells with no exact fit far more often, each a full candidate
     * scan.  (The ratchet does best with rowmajor; a given --order is used as
     * given.) */

    const bool greedy_run = (g_break_mode == BREAK_STUCK && g_max_mismatch > 0);
    if (greedy_run) {
        if (g_jump)
            fprintf(stderr, "[warn] --jump has no effect in stuck mode: a greedy dive "
                            "never leaves a cell empty.\n");
        if (g_solution_limit != 1)
            fprintf(stderr, "[warn] --max_emitted has no effect in stuck mode; "
                            "--restarts governs how many boards are produced.\n");
    }

    /* Dive randomness is seeded from system noise only - there is deliberately no
     * --rng_seed, so runs are not reproducible by design. */
    {
        struct timespec ts_m, ts_r;
        clock_gettime(CLOCK_MONOTONIC, &ts_m);
        clock_gettime(CLOCK_REALTIME,  &ts_r);
        g_rng_master = splitmix64((uint64_t)ts_m.tv_nsec * 0x9E3779B97F4A7C15ULL
                                ^ (uint64_t)ts_r.tv_sec
                                ^ ((uint64_t)ts_r.tv_nsec << 17)
                                ^ ((uint64_t)getpid() << 32));
    }

    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    g_t_start_wall = omp_get_wtime();
    omp_init_lock(&g_best_lock);
    atomic_init(&g_best_pure_floor, 0);
    atomic_init(&g_best_mm_floor, 0);
    if (g_best_output > 0) {
        g_best_pure = xmalloc((size_t)g_best_output * sizeof(BestPartial));
        g_best_mm   = xmalloc((size_t)g_best_output * sizeof(BestPartial));
    }

    if (g_print_cmd)
        print_cmd(argv[0], seed_path, csv_path, out_path, holes_path, nt);
    printf("=== E555 backtracker [build %s] ===\n",
           E555_BUILD_TAG);
    printf("  build=%s\n", E555_BUILD_TAG);
    printf("  seed=%s\n  csv=%s\n  out=%s\n", seed_path, csv_path, out_path);
    printf("  threads=%d  verbose=%s\n", nt, g_verbose ? "yes" : "no");
    printf("  board_size=%dx%d  pieces=%d\n", PUZZLE_SIDE, PUZZLE_SIDE, NUM_PIECES);
    printf("  rotate=%d CCW  (output_frame=%s)\n",
           g_rotation * 90, g_rotation > 0 ? "original" : "unchanged");
    printf("  start_row=%lld num_rows=%lld%s\n", g_row_start, g_count,
           g_count == 0 ? " (0 = all remaining)" : "");
    if (g_holes_auto)
        printf("  holes=auto  hole_cells=%d  (built from each board, rotated frame; donors "
               "<= %d, units <= %d, exhaustive search for holes touching <= %d breaks: "
               "%llu nodes each)\n", g_hole_cells, HOLE_DONORS, HOLE_UNITS, HOLE_EXACT_BREAKS,
               (unsigned long long)HOLE_NODES);
    else if (holes_path)
        printf("  holes=%s (interpreted in rotated frame)\n", holes_path);
    if (g_best_output > 0) printf("  best_n=%d\n", g_best_output);
    else                   printf("  best_n=off\n");
    printf("  parallel_requested=%s", parallel_mode_name(g_parallel_mode));
    if (g_parallel_mode != PAR_RECORDS)
        printf("  target_frontier=%d (auto)", nt * SPLIT_TASKS_PER_THREAD);
    printf("\n");
    if (g_stop_active)
        printf("  stop_%s=%d%s  with_frame=%s  with_clue_regions=%s\n",
               g_stop_isrow ? "row" : "column", g_stop_n,
               g_reverse ? " (far side)" : "", g_with_frame ? "on" : "off",
               g_with_clue_regions ? "on" : "off");
    const bool side_growth = order_is_side_growth(g_order_mode);
    printf("  order=%s%s%s  jump=%s  completion_feasibility=%s\n",
           order_name(g_order_mode), g_reverse ? " (reverse)" : "",
           g_frame_last ? " (frame last)" : "", g_jump ? "on" : "off",
           g_jump ? "soft-for-partials" :
           (side_growth ? "soft-side-growth" : "hard-prune"));
    if (g_order_mode == ORD_2SIDES) {
        printf("  side_engine=E555 literal static sequence; no MRV; exact DFS; dead cells deferred\n");
        printf("  side_sweep=left/right layers; every row advances one cell per side before the next inset\n");
        printf("  side_policy=exact-only; FC/color/Hall completion prunes are bypassed by invariant\n");
    } else if (g_order_mode == ORD_4SIDES) {
        printf("  side_engine=E555 literal static sequence; no MRV; exact DFS; dead cells deferred\n");
        printf("  side_sweep=left/right/bottom/top ring layers; the exterior ring is processed first\n");
        printf("  side_policy=exact-only; FC/color/Hall completion prunes are bypassed by invariant\n");
    }
    printf("  hall=%s%s%s", effective_hall_name(), g_colour_count ? "" : "  colour_count=off",
           g_edge_supply ? "  edge_supply=on" : "");
    if (g_closing_cut) printf("  closing_cut=on");
    if (!order_uses_soft_completion(g_order_mode) && g_hall_mode == HALL_ADAPTIVE)
        printf("  stride=%d  small=%d", g_hall_stride, g_hall_small);
    printf("\n");
    if (g_holes_auto)
        printf("  breaks=each board's own minus one (--holes auto)");
    else
        printf("  breaks=%d (total break ceiling)", g_max_mismatch);
    if (g_max_mismatch > 0 || g_holes_auto) {
        if (g_holes_auto && !g_break_mode_given)
            printf("  break_mode=lds for holes touching <= %d breaks, else ratchet",
                   HOLE_EXACT_BREAKS);
        else
            printf("  break_mode=%s", break_mode_name(g_break_mode));
        if (g_break_mode == BREAK_LDS) {
            if (g_lds_max >= 0) printf("  lds_max=%d", g_lds_max);
            else                printf("  lds_max=auto(up to break budget)");
        }
        if (ratchet_runs) {
            if (g_ratchet_nodes > 0) printf("  ratchet_nodes=%llu", g_ratchet_nodes);
            else                     printf("  ratchet_nodes=0 (each search until exhausted)");
            if (g_ratchet_rollouts > 0) printf("  ratchet_rollouts=%d", g_ratchet_rollouts);
            else                        printf("  ratchet_rollouts=0 (commit the deepest)");
        }
    }
    printf("\n");
    if (g_holes_auto)
        printf("  engine=AUTO HOLES (each hole lifted and refilled under the board's breaks "
               "minus one; the exhaustive search proves a hole it cannot improve, the "
               "ratchet proves nothing)\n");
    else if (greedy_run)
        printf("  engine=GREEDY DIVES (no backtracking, always completes)"
               "  restarts=%lld  lcv=%s  -- fast triage, proves nothing\n",
               g_stuck_restarts, g_lcv ? "on" : "off");
    else if (g_break_mode == BREAK_RATCHET && g_max_mismatch > 0)
        printf("  engine=RATCHET (exact search between breaks, each break committed where it "
               "got stuck) -- proves nothing\n");
    else if (g_break_mode == BREAK_SCHEDULE)
        printf("  engine=SCHEDULE (depth-first; the breaks unlock one by one over the first "
               "%.0f%% of each tail%s; every completion lowers the ceiling)  "
               "restarts=%d  nodes=%llu per restart -- proves nothing\n",
               g_sched_spread_milli / 10.0, g_sched_isolated ? ", isolated" : "",
               g_sched_restarts, g_sched_nodes);
    else if (g_max_mismatch > 0)
        printf("  engine=exhaustive iterative deepening -- an exhausted level is a "
               "proof that no completion exists at that break count\n");
    {
        double el = g_time_limit_sec;
        if (el < 0.0) el = ((g_max_mismatch > 0 && g_break_mode != BREAK_SCHEDULE) ||
                            g_holes_auto) ? TIME_LIMIT_DEFAULT : 0.0;
        printf("  time_limit=");
        if (el > 0.0) printf("%gs/record", el); else printf("unlimited");
    }
    printf("\n");
    printf("  max_emitted=");
    if (g_solution_limit > 0) printf("%" PRIu64 " per record\n", g_solution_limit);
    else                      printf("all\n");
    if (g_release_row >= 0)
        printf("  early_release=%d,%d (emit right after placing cell (r=%d,c=%d); each "
               "record's K follows from --order; each release counts as a solution)\n",
               g_release_row, g_release_col, g_release_row, g_release_col);
    else if (release_on())
        printf("  early_release=%d (emit when %d searched cells remain; each release "
               "counts as a solution)\n", g_early_release, g_early_release);
    if (g_resume) {
        printf("  resume=on (rows with an identifier continue their search, the others "
               "start fresh; every row written carries one; one thread per record)\n");
        if (g_resume_score >= 0)
            printf("  resume_score=%d (rows scoring less are skipped and not written)\n",
                   g_resume_score);
    }
    if (g_test_node_budget)
        printf("  test node budget=%llu per record (E555_BT_NODE_BUDGET)\n",
               g_test_node_budget);
    printf("  dedup=%s  status_report=%s\n",
           g_dedup ? "on (default)" : "off",
           g_write_status ? "on" : "off (use --status)");
    fflush(stdout);

    /* [1/5] Load seed */
    printf("\n[1/5] Loading seed...\n"); fflush(stdout);
    load_seed(seed_path);
    build_oriented_cache();
    build_spiralout_table();
    build_fit_index();
    if (g_closing_cut) closing_init();

    /* [2/5] Load holes */
    if (g_holes_auto) {
        printf("[2/5] Holes: built from each board (--holes auto).\n"); fflush(stdout);
    } else if (holes_path) {
        printf("[2/5] Loading holes file...\n"); fflush(stdout);
        char why[256];
        memset(g_holes, 0, sizeof(g_holes));
        if (!load_holes(holes_path, g_holes, why, sizeof(why)))
            fatal("holes file error: %s", why);
        int nholes = 0;
        for (int i = 0; i < NUM_PIECES; i++) if (g_holes[i]) nholes++;
        printf("[holes] %d positions marked forced-empty (in rotated frame)\n", nholes);
        g_holes_active = true;
        /* No stop-band interaction to guard here: a hole UNPLACES a cell so the
         * search can refill it, rather than forcing it to stay empty, so holes
         * inside the band are the ordinary way to open one for enumeration. */
    } else {
        printf("[2/5] No holes file.\n"); fflush(stdout);
    }

    /* [3/5] Prepare output.  output.csv is always re-feedable.  The status CSV
     * is opt-in via --status.  The checkpoint is removed only after a clean
     * completion. */
    printf("[3/5] Preparing output files...\n"); fflush(stdout);

    char status_csv_path[PATH_MAX], pure_csv_path[PATH_MAX], mm_csv_path[PATH_MAX];
    char ckpt_csv_path[PATH_MAX];
    snprintf(status_csv_path,  sizeof(status_csv_path),  "%s.status.csv",         out_path);
    snprintf(pure_csv_path, sizeof(pure_csv_path), "%s.best_pure.csv",      out_path);
    snprintf(mm_csv_path,   sizeof(mm_csv_path),   "%s.best_mismatch.csv",  out_path);
    snprintf(ckpt_csv_path, sizeof(ckpt_csv_path), "%s.checkpoint.csv",     out_path);
    /* Sidecar naming as elsewhere here, carrying the band size the way the
     * beamer's beam_completions_<border>_<stop_row>.csv does, so a directory of
     * results says which row or column each file stopped at. */
    char band_csv_path[PATH_MAX];
    if (g_stop_active)
        snprintf(band_csv_path, sizeof(band_csv_path), "%s.stop_%s%d%s.csv",
                 out_path, g_stop_isrow ? "row" : "col", g_stop_n,
                 g_reverse ? "_rev" : "");

    const char *stream_hdr = g_resume
      ? "# E555 backtracker -- best board per record (original frame) + where its "
        "search stopped\n"
        "# fields: config_id,score,resume_id,pos_0,...,pos_255,rot_0,...,rot_255\n"
      : "# E555 backtracker -- best board per record (original frame)\n"
        "# fields: config_id,score,pos_0,...,pos_255,rot_0,...,rot_255\n";
    const char *status_hdr =
        "config_id,sol_id,valid,status,order,parallel_mode,hall_mode,"
        "n_placed,n_empty,holes_applied,elapsed_sec,local_solutions,"
        "max_recursive_depth,max_placement_attempted,first_dead_depth,"
        "first_dead_row,first_dead_col,init_feasibility_code,"
        "dfs_visits_total,dfs_piece_tests_total,dfs_fit_ok_total,"
        "dfs_color_type_rejects_total,dfs_fc_rejects_total,"
        "dfs_hall_calls_total,dfs_hall_rejects_total,"
        "best_deepest_row,best_deepest_col,best_n_added,"
        "best_pieces,best_connected_edges,best_broken_edges,root_deficiency\n";

    g_stream_csv = fopen(out_path, "w");
    if (!g_stream_csv) fatal("cannot create %s: %s", out_path, strerror(errno));
    if (fputs(stream_hdr, g_stream_csv) == EOF)
        fatal("cannot write header to %s", out_path);
    checked_fflush(g_stream_csv, out_path);
    printf("  best-per-record -> %s\n", out_path);
    g_ckpt_csv = fopen(ckpt_csv_path, "w");
    if (!g_ckpt_csv) fatal("cannot create %s: %s", ckpt_csv_path, strerror(errno));
    if (fputs("# E555 backtracker -- crash-recovery checkpoint "
              "(append-only; LAST line per record = its best so far; removed on "
              "clean completion)\n"
              "# fields: config_id,score,pos_0,...,pos_255,rot_0,...,rot_255\n",
              g_ckpt_csv) == EOF)
        fatal("cannot write header to %s", ckpt_csv_path);
    checked_fflush(g_ckpt_csv, ckpt_csv_path);
    printf("  checkpoint      -> %s (crash recovery; removed on clean exit)\n",
           ckpt_csv_path);
    if (g_stop_active) {
        g_band_csv = fopen(band_csv_path, "w");
        if (!g_band_csv) fatal("cannot create %s: %s", band_csv_path, strerror(errno));
        if (fprintf(g_band_csv,
                    "# E555 backtracker -- every completed --stop_%s %d band%s%s%s "
                    "(original frame)\n"
                    "# cells outside the band are unplaced (%d)%s; feed to "
                    "E555_finalizer --finalize_from %d\n"
                    "# fields: config_id,score,pos_0,...,pos_255,rot_0,...,rot_255\n",
                    g_stop_isrow ? "row" : "column", g_stop_n,
                    g_reverse ? " (anchored at the far side)" : "",
                    g_with_frame ? " + the complete outer frame" : "",
                    g_with_clue_regions ? " + the five 2x2 clue blocks" : "",
                    CSV_UNPLACED, g_clue_mask ? ", but for the clues on their own cells" : "",
                    g_stop_n) < 0)
            fatal("cannot write header to %s", band_csv_path);
        checked_fflush(g_band_csv, band_csv_path);
        printf("  stop band       -> %s\n", band_csv_path);
    }
    if (g_write_status) {
        g_status_csv = fopen(status_csv_path, "w");
        if (!g_status_csv) fatal("cannot create %s: %s", status_csv_path, strerror(errno));
        if (fputs(status_hdr, g_status_csv) == EOF)
            fatal("cannot write header to %s", status_csv_path);
        checked_fflush(g_status_csv, status_csv_path);
        printf("  status          -> %s\n", status_csv_path);
    } else {
        printf("  status          -> disabled (add --status to write %s)\n", status_csv_path);
    }
    fflush(stdout);

    /* [4/5] Read CSV */
    printf("\n[4/5] Reading CSV...\n"); fflush(stdout);
    bool use_stdin = (strcmp(csv_path, "-") == 0);
    FILE *csv_f = use_stdin ? stdin : fopen(csv_path, "r");
    if (!csv_f) fatal("cannot open CSV '%s': %s", csv_path, strerror(errno));

    CsvRecord *records = NULL;
    int n_records = 0, cap = 0;
    long long n_comment = 0, n_unparseable = 0, n_filtered = 0, physical_line = 0;
    int n_ident = 0;   /* rows carrying a resume identifier */

    char *csvline = NULL; size_t csvline_cap = 0; ssize_t csvlen;
    while ((csvlen = getline(&csvline, &csvline_cap, csv_f)) >= 0) {
        physical_line++;
        const char *trim = csvline;
        while (*trim == ' ' || *trim == '\t') trim++;
        if (*trim == '#' || *trim == '\0' || *trim == '\n' || *trim == '\r') {
            n_comment++; continue;
        }

        char cid[CONFIG_ID_LEN] = {0};
        long long sid = 0;
        int pos[NUM_PIECES], rot[NUM_PIECES];
        char *ident = NULL;
        char why[256];

        if (!parse_csv_line(csvline, cid, &sid, pos, rot, &ident, why, sizeof(why))) {
            fprintf(stderr, "[warn] line %lld skipped: %s\n", physical_line, why);
            n_unparseable++; continue;
        }
        /* An identifier this run cannot honour stops the run here, before any
         * search: resuming it anyway would search the wrong tree. */
        if (ident) {
            n_ident++;
            if (g_resume) {
                ResumeId rid;
                if (!resume_parse(ident, &rid, why, sizeof(why)))
                    fatal("%s line %lld: %s", csv_path, physical_line, why);
                if (!resume_settings_match(&rid, why, sizeof(why)))
                    fatal("%s line %lld: the resume identifier does not fit this run: %s. "
                          "Rerun with the settings it was written with",
                          csv_path, physical_line, why);
            } else {
                free(ident);
                ident = NULL;
            }
        }
        if (n_records == cap) {
            cap = cap ? cap * 2 : 1024;
            records = xrealloc(records, (size_t)cap * sizeof(CsvRecord));
        }
        snprintf(records[n_records].config_id, CONFIG_ID_LEN, "%s", cid);
        records[n_records].sol_id = sid;
        memcpy(records[n_records].pos, pos, sizeof(pos));
        memcpy(records[n_records].rot, rot, sizeof(rot));
        records[n_records].resume_id = ident;
        n_records++;
    }
    free(csvline);
    if (!use_stdin) fclose(csv_f);

    printf("[csv] loaded=%d  comment_or_blank=%lld  unparseable=%lld  filtered=%lld\n",
           n_records, n_comment, n_unparseable, n_filtered);
    if (n_ident > 0 && !g_resume)
        printf("[csv] %d row(s) carry a resume identifier; without --resume each is "
               "searched as a plain board, from the board it holds\n", n_ident);
    if (n_ident > 0 && g_resume) {
        printf("[resume] %d row(s) continue an earlier search, %d start fresh\n",
               n_ident, n_records - n_ident);
        if (holes_path || g_clue_mask)
            printf("[resume] --holes and the clue flags apply to the %d fresh row(s) only\n",
                   n_records - n_ident);
    }
    fflush(stdout);

    if (n_records == 0) {
        printf("[done] No records to process.\n");
        checked_fclose(g_stream_csv, out_path);
        if (g_status_csv) checked_fclose(g_status_csv, status_csv_path);
        if (g_ckpt_csv) { checked_fclose(g_ckpt_csv, ckpt_csv_path); remove(ckpt_csv_path); }
        free(records);
        omp_destroy_lock(&g_best_lock);
        return EXIT_SUCCESS;
    }

    g_total_records = n_records;

    /* -- Select the processing window [proc_start, proc_start+proc_count) --
     * --start_row N is the 0-based index of the first data record to process
     * (comment and blank lines do not count); default 0.  --num_rows caps how
     * many records (file order); default 0 = every remaining record from
     * --start_row.  Blocks for parallel machines:
     * --start_row 0 --num_rows 100, --start_row 100 --num_rows 100, ... */
    if (g_row_start >= n_records) {
        printf("[done] --start_row %lld is past the last record (%d loaded).\n",
               g_row_start, n_records);
        checked_fclose(g_stream_csv, out_path);
        if (g_status_csv) checked_fclose(g_status_csv, status_csv_path);
        if (g_ckpt_csv) { checked_fclose(g_ckpt_csv, ckpt_csv_path); remove(ckpt_csv_path); }
        free(records);
        omp_destroy_lock(&g_best_lock);
        return EXIT_SUCCESS;
    }
    int proc_start = (int)g_row_start;
    int avail = n_records - proc_start;
    long long want = (g_count > 0) ? g_count : (long long)avail;
    int proc_count = (want < avail) ? (int)want : avail;
    int proc_end = proc_start + proc_count;        /* exclusive */

    /* Resolve automatic parallelism once the input window is known: a small
     * batch searches each record with every thread, so a few hard records do
     * not run on one thread each while the others idle. */
    ParallelMode requested_parallel = g_parallel_mode;
    if (g_resume)                       /* one cursor follows one serial DFS */
        g_parallel_mode = PAR_RECORDS;
    else if (g_parallel_mode == PAR_AUTO)
        g_parallel_mode = (proc_count <= nt) ? PAR_SEARCH : PAR_RECORDS;
    g_search_parallel = (g_parallel_mode == PAR_SEARCH);
    printf("[parallel] requested=%s resolved=%s (records=%d workers=%d)",
           parallel_mode_name(requested_parallel), parallel_mode_name(g_parallel_mode),
           proc_count, nt);
    if (g_resume)
        printf(" -- --resume: one thread per record%s",
               proc_count < nt ? ", so some workers stay idle" : "");
    printf("\n");

    /* -- --resume_score: rows whose board scores below S are skipped and not
     *    written.  Applied before the duplicate pass, so a row is never dropped
     *    as the duplicate of a twin that this filter then removes. -- */
    bool *skip_below = NULL;
    if (g_resume_score >= 0) {
        skip_below = xmalloc((size_t)n_records * sizeof(bool));
        int n_skip = 0;
        for (int i = 0; i < n_records; i++) {
            int s = csv_board_score(records[i].pos, records[i].rot);
            skip_below[i] = (s >= 0 && s < g_resume_score);
            if (skip_below[i] && i >= proc_start && i < proc_end) n_skip++;
        }
        printf("[resume] --resume_score %d: %d of %d row(s) score less and are skipped\n",
               g_resume_score, n_skip, proc_count);
    }

    /* -- mark records whose post-holes initial board repeats an earlier
     *    row (processed here or skipped below --start_row); they would exactly
     *    repeat that row's search.  Under --resume only the fresh rows take
     *    part: a row with an identifier is its own search state. -- */
    int *dup_of = xmalloc((size_t)n_records * sizeof(int));
    for (int i = 0; i < n_records; i++) dup_of[i] = -1;
    bool *dedup_exclude = NULL;
    if (g_resume) {
        dedup_exclude = xmalloc((size_t)n_records * sizeof(bool));
        for (int i = 0; i < n_records; i++)
            dedup_exclude[i] = records[i].resume_id != NULL || (skip_below && skip_below[i]);
    }
    if (g_dedup)
        build_duplicate_map(records, proc_end, proc_start, dup_of, dedup_exclude);
    else
        printf("[dedup] off by --no_dedup; every selected input row will be searched\n");

    /* [5/5] Search */
    signal(SIGINT, handle_stop);
    signal(SIGTERM, handle_stop);
    printf("\n[5/5] Searching %d of %d record(s) (window [%d,%d))...\n",
           proc_count, n_records, proc_start, proc_end);
    if (g_search_parallel) {
        printf("  search-parallel: records sequential; each DFS may use all %d worker(s).\n", nt);
    } else {
        printf("  record-parallel: up to %d records concurrently; each DFS is serial.\n", nt);
    }
    fflush(stdout);

    if (g_search_parallel) {
        for (int i = proc_start; i < proc_end; i++) {
            if (dup_of[i] >= 0) {
                report_duplicate(&records[i], i, &records[dup_of[i]], dup_of[i]);
                continue;
            }
            if (g_stop) { not_started(&records[i]); continue; }
            process_line(records[i].config_id, records[i].sol_id, i + 1,
                         records[i].pos, records[i].rot, NULL);
        }
    } else {
        #pragma omp parallel for schedule(dynamic,1) num_threads(nt)
        for (int i = proc_start; i < proc_end; i++) {
            if (skip_below && skip_below[i]) {
                #pragma omp atomic
                g_cnt_resume_below++;
                continue;
            }
            if (dup_of[i] >= 0) {
                report_duplicate(&records[i], i, &records[dup_of[i]], dup_of[i]);
                continue;
            }
            if (g_stop) { not_started(&records[i]); continue; }
            process_line(records[i].config_id, records[i].sol_id, i + 1,
                         records[i].pos, records[i].rot, records[i].resume_id);
        }
    }

    double wall = elapsed_wall();

    /* -- End-of-run summary -- */
    printf("\n=== E555 backtracker complete ===\n");
    if (g_stop)
        printf("  stopped by signal: yes  not_started=%" PRIu64 "  (%s)\n", g_cnt_not_started,
               g_resume ? "copied unchanged" : "not written");
    printf("  wall_time_sec          = %.3f\n", wall);
    printf("  records_loaded         = %d\n",   n_records);
    printf("  records_processed      = %" PRIu64 "\n", g_records_processed);
    printf("\n  By status:\n");
    printf("    invalid              = %" PRIu64 "\n", g_cnt_invalid);
    printf("    dropped(input>budget)= %" PRIu64 "\n", g_cnt_dropped);
    printf("    dropped(clue conflict)= %" PRIu64 "\n", g_cnt_clue_conflict);
    printf("    duplicate(post-holes)= %" PRIu64 "\n", g_cnt_duplicate);
    printf("    initially_infeasible = %" PRIu64 "\n", g_cnt_infeasible);
    printf("    hall_root_infeasible = %" PRIu64 "\n", g_cnt_hall_infeasible);
    printf("    solution             = %" PRIu64 "\n", g_cnt_solution);
    printf("    solution_cutoff      = %" PRIu64 "\n", g_cnt_solution_cutoff);
    printf("    no_solution          = %" PRIu64 "\n", g_cnt_no_solution);
    printf("    cutoff               = %" PRIu64 "\n", g_cnt_cutoff);
    if (g_holes_auto) {
        printf("    holes_auto_improved  = %" PRIu64 "  (%" PRIu64 " break(s) removed)\n",
               g_cnt_auto_improved, g_auto_removed);
        printf("    holes_auto_unchanged = %" PRIu64 "\n", g_cnt_auto_unchanged);
        printf("    not_complete         = %" PRIu64 "  (written unchanged)\n", g_cnt_auto_partial);
        printf("    no_break             = %" PRIu64 "  (written unchanged)\n", g_cnt_auto_perfect);
    }
    if (g_release_row >= 0)
        printf("    release_cell_closed  = %" PRIu64 "  (not searched, not written)\n",
               g_cnt_release_closed);
    if (release_on())
        printf("    released_boards      = %" PRIu64 "\n", g_total_solutions);
    else
        printf("    full_solutions       = %" PRIu64 "\n", g_total_solutions);
    if (g_stop_active) {
        /* The accept rate is the diagnostic that matters under --break_mode
         * stuck, whose dives take a minimal break when no exact fit exists and
         * so can reject every band they produce.  Without it a run that emitted
         * nothing looks like a bug rather than the mode working as designed. */
        uint64_t seen = g_band_emitted + g_band_rejected;
        printf("    bands_emitted        = %" PRIu64 "\n", g_band_emitted);
        printf("    bands_rejected_broken= %" PRIu64 "%s\n", g_band_rejected,
               seen ? "" : "  (no band was ever completed)");
        if (seen)
            printf("    band_accept_rate     = %.1f%%\n",
                   100.0 * (double)g_band_emitted / (double)seen);
    }
    if (g_resume) {
        printf("\n  Resume:\n");
        printf("    fresh                = %" PRIu64 "  (no identifier: searched from the start)\n",
               g_cnt_resume_fresh);
        printf("    continued            = %" PRIu64 "  (searched on from their identifier)\n",
               g_cnt_resume_continued);
        if (g_resume_score >= 0)
            printf("    skipped(below %3d)   = %" PRIu64 "  (not written)\n",
                   g_resume_score, g_cnt_resume_below);
        printf("    skipped(duplicate)   = %" PRIu64 "  (not written)\n", g_cnt_duplicate);
        printf("    skipped(done)        = %" PRIu64 "  (finished before: their file keeps "
               "them, not written)\n", g_cnt_resume_done_in);
        if (g_cnt_resume_mismatch)
            printf("    copied(mismatch)     = %" PRIu64 "  (identifier does not fit its "
                   "board; see RESUME MISMATCH above)\n", g_cnt_resume_mismatch);
        printf("    ended: done=%" PRIu64 "  stopped=%" PRIu64 " (time limit or signal)  "
               "after_board=%" PRIu64 " (next run starts after the board written)\n",
               g_cnt_end_done, g_cnt_end_stopped, g_cnt_end_after);
    }

    /* The scores of the rows just written; std is the population one (over n).
     * The median is the middle score, or the mean of the two middle ones for an
     * even count.  --resume_score takes an integer, so the line also gives the
     * one that keeps the rows at or above the median, with their count (ties
     * can make that more than half). */
    {
        uint64_t n = 0, ge = 0;
        double sum = 0.0, sumsq = 0.0;
        int smin = -1, smax = -1;
        for (int s = 0; s <= MAX_SCORE; s++) {
            if (!g_score_hist[s]) continue;
            if (smin < 0) smin = s;
            smax = s;
            n += g_score_hist[s];
            sum += (double)s * (double)g_score_hist[s];
            sumsq += (double)s * (double)s * (double)g_score_hist[s];
        }
        if (n == 0) {
            printf("\n  output scores: no boards written\n");
        } else {
            int mid[2] = { -1, -1 };              /* scores at ranks (n-1)/2 and n/2 */
            uint64_t want[2] = { (n - 1) / 2, n / 2 }, seen_n = 0;
            for (int s = 0; s <= MAX_SCORE; s++) {
                seen_n += g_score_hist[s];
                for (int k = 0; k < 2; k++)
                    if (mid[k] < 0 && seen_n > want[k]) mid[k] = s;
            }
            double median = 0.5 * (mid[0] + mid[1]);
            int keep_at = (mid[0] + mid[1] + 1) / 2;   /* ceil(median) */
            for (int s = keep_at; s <= MAX_SCORE; s++) ge += g_score_hist[s];
            double mean = sum / (double)n;
            double var = sumsq / (double)n - mean * mean;
            printf("\n  output scores: boards=%" PRIu64 " min=%d max=%d mean=%.2f std=%.2f "
                   "median=%.1f (--resume_score %d keeps %" PRIu64 ")\n",
                   n, smin, smax, mean, var > 0.0 ? sqrt(var) : 0.0, median, keep_at, ge);
        }
    }

    if (g_cnt_infeasible > 0) {
        printf("\n  Initial infeasibility breakdown:\n");
        const char *fnames[6] = { "ok", "type_mismatch", "color_deficit",
                                  "color_odd_surplus", "empty_exact_domain",
                                  "edge_supply" };
        for (int k = 0; k < 6; k++) {
            if (g_feas_code_cnt[k])
                printf("    %-22s = %" PRIu64 "\n", fnames[k], g_feas_code_cnt[k]);
        }
    }

    /* -- Best partial boards (only with --best_n): PURE and MISMATCH -- */
    if (g_best_output > 0) {
        printf("\n  Best partial boards reached (top-%d per track):\n", g_best_output);
        if (g_best_pure_count == 0 && g_best_mm_count == 0)
            printf("    (none -- no search was performed)\n");
        if (g_best_pure_count > 0) {
            const BestPartial *bp = &g_best_pure[0];
            printf("    PURE     #1: row %lld/%d %s  pieces=%d (added %d)  connected=%d  broken=0  deepest=(r=%d,c=%d)\n",
                   bp->row_num, g_total_records, bp->record_id, bp->n_total, bp->n_added,
                   bp->n_connected, bp->deepest_row, bp->deepest_col);
            char title[CONFIG_ID_LEN + 160];
            snprintf(title, sizeof(title),
                     "=== Best PURE #1: row %lld/%d %s  pieces=%d (added %d)  connected=%d  broken=0 ===",
                     bp->row_num, g_total_records, bp->record_id, bp->n_total, bp->n_added, bp->n_connected);
            print_board_ascii(stdout, (const Board *)&bp->board, title);
        }
        if (g_best_mm_count > 0) {
            const BestPartial *bp = &g_best_mm[0];
            printf("    MISMATCH #1: row %lld/%d %s  pieces=%d (added %d)  connected=%d  broken=%d  deepest=(r=%d,c=%d)\n",
                   bp->row_num, g_total_records, bp->record_id, bp->n_total, bp->n_added,
                   bp->n_connected, bp->n_broken, bp->deepest_row, bp->deepest_col);
            char title[CONFIG_ID_LEN + 160];
            snprintf(title, sizeof(title),
                     "=== Best MISMATCH #1: row %lld/%d %s  pieces=%d (added %d)  connected=%d  broken=%d "
                     "($ marks broken edges) ===",
                     bp->row_num, g_total_records, bp->record_id, bp->n_total, bp->n_added,
                     bp->n_connected, bp->n_broken);
            print_board_ascii(stdout, (const Board *)&bp->board, title);
        }
        write_partials_track(pure_csv_path, "pure",     g_best_pure, g_best_pure_count);
        write_partials_track(mm_csv_path,   "mismatch", g_best_mm,   g_best_mm_count);
    }

    printf("\n  best_per_record_csv      = %s\n", out_path);
    if (g_status_csv)          printf("  status_csv               = %s\n", status_csv_path);
    if (g_best_pure_count > 0) printf("  best_partials_pure_csv   = %s\n", pure_csv_path);
    if (g_best_mm_count   > 0) printf("  best_partials_mm_csv     = %s\n", mm_csv_path);
    fflush(stdout);

    /* The same list, in a file a script can read. This run writes up to five
     * CSVs whose names it derives from out_path, and nothing downstream knew
     * the four sidecars existed -- they had to be guessed or globbed for. The
     * conditions here are the ones printed just above: a path is listed only
     * when it actually holds boards. An empty file means the run emitted
     * nothing, which is a real answer rather than an error. */
    {
        char man_path[PATH_MAX];
        snprintf(man_path, sizeof(man_path), "%s.outputs.txt", out_path);
        FILE *mf = fopen(man_path, "w");
        if (mf) {
            fprintf(mf, "%s\n", out_path);
            if (g_band_csv)            fprintf(mf, "%s\n", band_csv_path);
            if (g_status_csv)          fprintf(mf, "%s\n", status_csv_path);
            if (g_best_pure_count > 0) fprintf(mf, "%s\n", pure_csv_path);
            if (g_best_mm_count   > 0) fprintf(mf, "%s\n", mm_csv_path);
            fclose(mf);
            printf("  outputs_txt              = %s\n", man_path);
        }
    }

    checked_fclose(g_stream_csv, out_path);
    if (g_status_csv) checked_fclose(g_status_csv, status_csv_path);
    if (g_ckpt_csv) {
        FILE *f = g_ckpt_csv;
        g_ckpt_csv = NULL;             /* no writers past this point */
        checked_fclose(f, ckpt_csv_path);
        if (remove(ckpt_csv_path) != 0)
            fprintf(stderr, "[warn] could not remove %s: %s\n",
                    ckpt_csv_path, strerror(errno));
    }
    free(g_best_pure);
    free(g_best_mm);
    free(dup_of);
    free(dedup_exclude);
    free(skip_below);
    for (int i = 0; i < n_records; i++) free(records[i].resume_id);
    free(records);
    omp_destroy_lock(&g_best_lock);
    return EXIT_SUCCESS;
}
