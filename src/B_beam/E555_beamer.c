/*
 * E555_beamer.c -- Stage B of the E555 pipeline: 5-5-5 beam search.
 *
 * Wide-beam, level-by-level search over the Eternity II board (16x16, 256
 * pieces). Rows are 0-indexed bottom-up: row 0 = bottom border, inner rows
 * 1..14, row 15 = top border.
 *
 * WHAT IT DOES
 *   Reads the seed and ONE Stage A boundary arrangement, builds (or mmaps from
 *   the --db_file cache) the single 5-piece database DB_5pieces, enumerates the
 *   legal bottom-row and left-column orderings, ranks both by fan-out, and
 *   sweeps the most productive (bottom x left-column) configurations. With
 *   --random_edges there is no Stage A input at all: bottoms and left columns
 *   are sampled at random from the seed's edge pieces (the best of 32 random
 *   draws each by fan-out rank, drawn biased and filtered under
 *   --exhaust_border_color), so the search can run indefinitely,
 *   generating partials over ever-fresh border combinations;
 *   --exhaust_border_color makes each such border use up one frame colour
 *   within the rows it writes. Each configuration
 *   is searched by ONE beam of --beam_width partial boards, advanced one row at
 *   a time:
 *     EXPAND      every beam board fills its next row left-to-right as three
 *                 5-piece segments drawn from the ONE database -- A (cols 1-5)
 *                 keyed by the fixed left edge's right color, B (cols 6-10) keyed
 *                 by A's exposed right color, C (cols 11-15) keyed by B's, whose
 *                 5th bottom is an edge-interface color so the right edge appears
 *                 automatically. Exact disjointness + color-parity checks.
 *     SCORE       each child is ranked by the options it keeps open one row up
 *                 (segment-A exact cell + B/C fan-out table) plus the Mahalanobis
 *                 color-usage term.
 *     SELECT      pooled children are deduplicated by frontier signature (keeping
 *                 the best score per signature), ranked, and pruned to the row's
 *                 effective width by a score band with a per-parent offspring cap
 *                 plus a random band whose share follows the frac_rand schedule.
 *     MATERIALIZE survivors become the next beam; their moves go to the ancestry
 *                 log from which emitted boards are reconstructed.
 *   A beam whose child pool comes up EMPTY is abandoned. That is a HEURISTIC
 *   extinction, not a proof: the generator keeps a bounded number of children
 *   per segment-A record, spends a bounded quota per parent, and starts from an
 *   already-pruned beam, so an empty pool means only that this bounded search
 *   found no child from the states it still held. Boards reaching --stop_row
 *   (default 11) are appended to the completions CSV, best-scored first, up to
 *   EMIT_MAX per config -- no lookahead is applied at the stop row; whether a
 *   row fits above it is deliberately left to the next stage.
 *
 * BACKTRACKING (--backtrack_row N)
 *   The beam stops at row N, whose best --backtrack_row_factor x width boards
 *   (0: every candidate, raw) are then searched exhaustively, cell by cell in
 *   row-major order, up to --stop_row: parity at every row and clue pins, and
 *   under --lambda_corners at least one top corner still closable (a TL or TR
 *   block alive) at every row. Every completing board is emitted, exact
 *   duplicates aside and without the EMIT_MAX cap -- first extended column by
 *   column above the stop row, from its deepest zero-break prefix
 *   (--extend_nodes, --backtrack_min_col), or, under --sideburns K[,F],
 *   with its first and last K columns completed to row 15 (sb_board). See
 *   backtrack_emit and extend_board. A stop-row board whose top row nearly
 *   repeats the previous one's is dropped first (--no_top_dedup keeps it); under
 *   --backtrack_min_col K a partial row whose column 1 can no longer be
 *   stacked to row 14 is cut on the spot (col_reach), which drops no written
 *   board. --exhaust_inner_color N marks N inner colours per configuration,
 *   those its bottom row and left column commit most fully (under
 *   --random_edges each bottom keeps the best of (N+1)^3 left columns, twice
 *   that many with --exhaust_border_color), biases
 *   the beam toward using them up, and keeps only boards that have used them
 *   up completely, inner and edge pieces, by the stop row (exin_*). auto1 /
 *   auto2 mark nothing from the border: after row 4 the beam votes for the
 *   colours its boards already have fewest faces of (exin_auto_mark).
 *
 * END DIVES (--end_dive M --emit_score S)
 *   Instead of being written, each stop-row board is completed to 256 pieces
 *   by M greedy random dives that allow broken edges (the backtracker's stuck
 *   mode), in two stages, the second learning from each board's best dives;
 *   --end_polish R then hill-climbs and kicks the best ones. The best
 *   completion per board is written if it has >= S connected edges, sorted
 *   by score. The engine is src/C_tail/E555_dive.c.
 *
 * WIDTH AND RANDOMNESS SCHEDULES
 *   The beam expands late, where extinction pressure is highest: half of the
 *   extra (--beam_expand - 1) x width arrives at --beam_expand_row - 1, the rest
 *   at --beam_expand_row, and the per-parent offspring cap doubles there: late
 *   rows get more room to thread the few remaining legal completions. The
 *   random selection band does NOT taper -- --frac_rand is flat across rows.
 *
 * RANDOMNESS
 *   Runs are intentionally NOT reproducible unless --rng_seed is given: by default
 *   the master seed comes from the clock and the process id (and is printed),
 *   so repeated runs sample uncorrelated regions of the search space.
 *
 * COMPILE / RUN
 *   gcc -Wall -Wextra -O3 -march=native -fopenmp \
 *       E555_database.c ../C_tail/E555_dive.c E555_beamer.c -o E555_beamer -lm
 *   ./E555_beamer --help
 */

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <omp.h>
#include <float.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#include "E555_beamer.h"
#include "../C_tail/E555_dive.h"

/* Beam-row segment-B retries: if a conflict-free B chain admits no conflict-free
   C completion, try the next conflict-free B, up to this many, before giving up
   on the A record. Deep rows are conflict-dominated; without the fallback a
   viable A chain can be lost to one unlucky B pick. */
#define B_TRY 4

/* Largest --bc_window side. Nothing is sized by it -- the window keeps one
   running best, not an array -- but b_left is B_TRY + nB - 1 in an int, so an
   unbounded nB would overflow it negative and the B loop would never run, which
   would empty the beam silently instead of merely slowing it. */
#define BC_WINDOW_MAX 128

/* Stop-row emission safety cap (lines per config; the CSV rows are ~2 KB). */
#define EMIT_MAX 1000000u

static uint64_t g_master_seed = 0;

/* Measured defaults (PROJECT_E555.md 5.13). The backtracker's, its factor and
   min_col and the centre clue are applied in main after the parse, where their
   flags are not given. */
#define DEF_WIDTH     2000
#define DEF_STOP_ROW  10
#define DEF_BT_ROW    6        /* --backtrack_row, when --stop_row is above it */
#define DEF_BT_FACTOR 5        /* --backtrack_row_factor, with the backtracker */
#define DEF_MIN_COL   3        /* --backtrack_min_col, with the column extension */
#define DEF_LAMBDA_J  3.0
#define DEF_LAMBDA_M  2.0
#define DEF_TIME_K    3.0      /* --time_limit auto: K */
#define DEF_EMIT_DIVE 450      /* --emit_score with --end_dive; 0 without */
static uint32_t g_beam_width      = DEF_WIDTH;
static uint32_t g_stop_row        = DEF_STOP_ROW;
/* --backtrack_row N (0 = off): the beam stops at row N, and its roots are
   searched exhaustively, cell by cell, up to --stop_row. */
static uint32_t g_backtrack_row   = 0;
static bool     g_backtrack_off   = false;   /* --backtrack_row 0 */
static bool     g_no_clue_center  = false;   /* --no_clue_center */
/* --backtrack_row_factor M: row N is an ordinary beam row and its best
   M x (row width) boards are the roots; 0 = every row-N candidate, expanded
   as a stop row and kept raw (the behaviour before the flag). */
static uint32_t g_bt_factor       = 2;       /* DEF_BT_FACTOR unless given */
/* --root_with_Maha: the roots that factor selects are ranked with the
   Mahalanobis correction too (maha_scores); by default it is left out there. */
static bool     g_root_maha       = false;
/* --extend_nodes N: every board the backtracker completes at --stop_row is
   extended by an exhaustive column-major search over rows stop+1..14, cols
   1..14, of at most N nodes, and written from its deepest zero-break prefix
   (0 = off). --backtrack_min_col K writes only boards whose extension fills
   at least K whole columns. See extend_board. */
static uint32_t g_extend_nodes    = 100000;
#define EXT_NODES_INF UINT32_MAX          /* --extend_nodes < 0: no node limit */
static inline uint64_t ext_cap(void) {
    return g_extend_nodes == EXT_NODES_INF ? UINT64_MAX : (uint64_t)g_extend_nodes;
}
static inline long long ext_nodes_arg(void) {      /* as --extend_nodes takes it */
    return g_extend_nodes == EXT_NODES_INF ? -1LL : (long long)g_extend_nodes;
}
static bool     g_cap_top         = true;    /* --cap_top: close the top-left border exactly */
static uint32_t g_bt_min_col      = 0;
/* --sideburns K[,F]: instead of the extension, every stop-row board gets its
   first and last K columns completed up to row T (--sideburns_top, default 15),
   re-tiling their rows 0..F (default F = the backtrack row) for pieces. 0 = off.
   See sb_board. */
static int      g_sb_K            = 0;
static int      g_sb_F            = -2;      /* -2: not given, the backtrack row */
static int      g_sb_T            = PUZZLE_SIDE - 1;  /* --sideburns_top: the bands' last filled row */
static bool     g_sb_T_set        = false;
#define SB_DEFAULT_NODES 10000000u           /* --extend_nodes default under --sideburns */
/* --center_block C[,R]: instead of the extension, every stop-row board gets the
   C centre columns c0..c1 filled up to row 15; under --incomplete_top a board
   without a complete block is written to the partials at its longest run when
   that run completes row R (default 13). 0 = off. See cb_board. */
static int      g_cb_C            = 0;
static int      g_cb_R            = PUZZLE_SIDE - 3;
static int      g_cb_c0 = 0, g_cb_c1 = -1;       /* the block's columns */
/* --free_top_clue (with --clue_corners): the extension treats the two row-13
   clue cells as ordinary ones and may place the top-LEFT clue (13,2) on any
   cell above the stop row. The top-RIGHT clue (13,13) stays held through the
   extension, so it never lands in the left columns, and is then left off the
   board for the dives to place among the open top-right cells. Rows up to the
   stop row hold both in reserve. */
static bool     g_free_top_clue   = false;
/* The row-13 clue entries of g_clue: top-left on (13,2), top-right on (13,13). */
#define CLUE_TOP_LEFT  3
#define CLUE_TOP_RIGHT 4
/* A backtracker pin beside PIN_PIECE/PIN_TOPCOLOR (E555_database.h): the
   colour the cell must show to its RIGHT (bt_band_pins). */
#define PIN_RIGHTCOLOR 2
/* The top-row near-duplicate filter (--no_top_dedup turns it off): a stop-row
   board whose top row repeats the previous one's columns 1..K and differs from
   it in at most one other cell is dropped before its extension (under
   --sideburns: the same band cells as any earlier board of the configuration,
   the centre within one cell; sb_twin_keys). See bt_close_row. */
static bool     g_top_dedup       = true;
/* Under --backtrack_min_col K the backtracker cuts a partial row as soon as
   its column 1 can no longer be stacked to row 14, and a stop-row cell of
   columns 2..K whose top nothing can sit on. Set from K; see col_reach. */
static bool     g_col_check       = false;
/* --backtrack_unlock_right H,U (H = 0: off): the backtracker's board is the
   block of rows 0..U-1 whole and rows U..S x columns 0..W, W = 15-H. A root
   gives back columns W+1..15 of its rows U..N (none when U > N), rows N+1..S
   are searched over columns 1..W from row U on and whole below it, and the
   layered extension (layer_extend) grows the band around the block. U defaults
   to N+1; U = 0 also gives back row 0's band part. g_last_inner is the last
   column a narrow row fills (W; 14 when off) and g_block_mask the columns a
   narrow row carries (all of them when off); last_inner(r) and block_mask(r)
   give a row's own, so the default path reads the values it always did. */
static uint32_t g_unlock_right    = 0;
static uint32_t g_unlock_row      = 0;
static bool     g_unlock_row_set  = false;
static uint32_t g_unlock_noop     = 0;     /* H of an unlock row above the stop row: off */
static int      g_last_inner      = EDGE_LEN;
static uint16_t g_block_mask      = ROWMASK_FULL;
static inline bool unlock_narrow(int r) { return g_unlock_right && r >= (int)g_unlock_row; }
static inline int  last_inner(int r) { return unlock_narrow(r) ? g_last_inner : EDGE_LEN; }
static inline uint16_t block_mask(int r) { return unlock_narrow(r) ? g_block_mask : ROWMASK_FULL; }
/* Is cell (r, c) in the block (the searched board up to the stop row)? */
static inline bool unlock_in_block(int r, int c) {
    return r <= (int)g_stop_row && (!unlock_narrow(r) || c <= g_last_inner);
}
/* --clue_corners: the backtracker pins the row-13 clues too (bt_band_pins). */
static bool     g_band_pins       = false;
static bool     g_cap_top_set     = false;
/* --prefix: written in front of the configuration id in every board name. */
static char     g_prefix[40]      = "";
/* Boards found at the stop row and written, this configuration's and the
   run's (cfg_count_written). */
static uint64_t g_cfg_found = 0, g_cfg_written = 0, g_found_total = 0, g_written_total = 0;
static char     g_board_id_str[140] = "c0";

static bool     g_backtrack_row_set = false;
static bool     g_bt_factor_set = false;
static bool     g_extend_set = false, g_min_col_set = false;
/* The row the beam treats as its last: the stop row, or the backtrack row,
   whose candidates (or, under --backtrack_row_factor M > 0, its best M x width
   boards) are the backtracker's roots. */
static inline uint32_t gen_stop_row(void) { return g_backtrack_row ? g_backtrack_row : g_stop_row; }
/* Is `row` expanded as a stop row (every completion, no lookahead, raw
   ranking)? The stop row always is; the backtrack row only under
   --backtrack_row_factor 0, otherwise it is an ordinary beam row whose
   selection gives the roots. */
static inline bool row_is_stop(uint32_t row) {
    return row == g_stop_row || (g_backtrack_row && row == g_backtrack_row && g_bt_factor == 0);
}
/* --end_dive M (0 = off): stop-row boards are completed by M random dives
   each and emitted by score (>= --emit_score S) instead of written as found. */
#define DV_M_DEFAULT 10000         /* --end_dive without a value */
#define SL_M_DEFAULT 500           /* --solid without a value (5.13) */
#define SL_MIN_DEFAULT 246         /* --solid_min */
#define SL_MIN_DIVE_DEFAULT 245    /* --solid_min, under --end_dive (5.13) */
#define SL_DIVE_DEFAULT 1000       /* --end_dive without a value, under --solid */
#define SL_POLISH_DEFAULT 3000     /* --end_polish, under --solid --end_dive */
static uint32_t g_end_dive       = 0;
static uint32_t g_solid          = 0;     /* --solid [M]: solid dives per board; 0 = off */
static int      g_solid_min      = SL_MIN_DEFAULT;   /* --solid_min K */
static bool     g_solid_min_set  = false;
static int      g_solid_wall     = 3;     /* --solid_wall_holes N: --sideburns tickets with >= N forced holes are cut */
static bool     g_solid_wall_set = false;
static uint64_t g_solid_queued   = 0;     /* boards queued into this configuration's solid batch */
/* --keep_fillable [B[,T]]: keep the best B% of a configuration's stop-row boards
   and the best T% of what the extension, --sideburns or --center_block makes of
   them (tickets), by matching count (mt_score).
   100 = all of them, no count taken: the filter is off unless asked for. */
#define MT_B_DEFAULT 50                   /* a bare --keep_fillable */
#define MT_T_DEFAULT 30
static int      g_mt_B = 100, g_mt_T = 100;
static bool     g_mt_set = false;
/* Boards a configuration's solid batch takes, at most: each costs ~2.3 KB in the
   dive engine, and --incomplete_top can find millions (--sideburns). */
#define SL_QUEUE_CAP (1u << 18)
static uint64_t g_solid_dropped = 0, g_solid_dropped_total = 0;   /* past the cap */
/* Room in this configuration's solid batch? Counts a drop when there is none. */
static inline bool solid_room(void) {
    if (g_solid_queued < SL_QUEUE_CAP) return true;
    g_solid_dropped++;
    return false;
}
static int      g_solid_cfg_best = -1;    /* this configuration's solid batch: best pieces, */
static uint64_t g_solid_cfg_pass = 0;     /* ... boards with >= --solid_min */
static uint64_t g_solid_pass_total = 0;
/* Boards go to the dive engine (its cell form), not to the file as text. */
static inline bool dive_form(void) { return g_end_dive || g_solid; }
static int      g_emit_score     = 0;     /* --emit_score S; resolved after the parse */
static int      g_end_polish     = -1;    /* --end_polish R; -1 = off */
static int      g_corner_seeds   = 4;     /* --corner_seeds N; 0 = off */
static bool     g_emit_score_set = false;
/* Does --backtrack_min_col drop boards? Under --backtrack_unlock_right it counts
   the band columns allowed to stay open, so K = R (its default there) drops
   none. */
static inline bool mincol_cuts(void) {
    return g_unlock_right ? g_bt_min_col < g_unlock_right : g_bt_min_col > 0;
}
/* --emit_score as a floor on written boards without --end_dive (unlock only). */
static inline bool score_cuts(void) {
    return g_unlock_right && g_emit_score_set && !dive_form();
}
static uint32_t g_beam_expand     = 1;
static uint32_t g_beam_expand_row = 7;
static double   g_lambda_maha     = DEF_LAMBDA_M;   /* --lambda_Mahalanobis, in score-SD */
static double   g_frac_rand       = 0.0;   /* flat across rows; see below */
/* Share of the beam reserved as a per-orientation floor, split evenly over the
   four orientations (so K/8 each). Not a CLI knob: it exists to stop one
   orientation crowding the others out, and unused floor is handed straight
   back to the score ranking, so there is nothing to tune. */
#define CLUE_FLOOR_FRAC 0.5
static uint16_t g_clue_ci[4][CLUE_N];      /* catalog index of each oriented clue */
static double   g_lambda_J        = DEF_LAMBDA_J;   /* --lambda_J, the closure weight */
static uint32_t g_bc_nB           = 8;      /* --bc_window nB,nC; 1,1 = legacy */
static uint32_t g_bc_nC           = 8;
static double   g_bc_accept       = 0.9;    /* --bc_window_accept F: P(keep the best) */
static uint32_t g_parent_cap      = 4;
static bool     g_parent_cap_set  = false;
static uint32_t g_pool_factor     = 150;
/* Segment-A decode budget per requested child. Was --scan_factor; a sweep found
   8192 BYTE-identical to 1024 over 219 beam rows, because the per-parent quota
   is what actually binds (and at a starved row neither does), so it is a fixed
   safety valve against a pathological cell rather than a knob. */
#define SCAN_FACTOR 1024u
static const char *g_out_dir      = "beam_out";
static const char *g_db_file      = NULL;
static bool     g_random_edges    = false;

static uint32_t g_start_row        = 0;
static uint32_t g_num_rows         = 0;   /* rows to sweep; 0 = every remaining row of rotation.csv */
static bool     g_exhaust          = false;   /* --exhaust_border_color */
/* --exhaust_inner_color N (0 = off): N inner colours are marked per
   configuration from its border (exin_mark), the beam is biased toward
   placing them (--lambda_exhaust_inner, exin_bonus), and every board must have
   used them up completely -- inner and edge pieces -- by the stop row
   (exin_ok). g_exin_tol: per row the tolerance of --exhaust_check, -1 where
   none is; g_exin_f: the row's check counts marked faces left (ROW:fK), not the
   residual. See the exin_* section. */
#define EXIN_LAMBDA_DEFAULT 0.15
#define EXIN_CK_MAX 16
static uint32_t g_exhaust_inner    = 0;
/* --exhaust_inner_color auto1|auto2: no marks from the border; after row
   EXIN_AUTO_ROW the beam votes (each board for its N eligible colours with the
   fewest faces left) and the N most voted become the configuration's marks
   (exin_auto_mark). Default soft check at EXIN_AUTO_CK_ROW. */
static bool     g_exin_auto        = false;
#define EXIN_AUTO_ROW    4
#define EXIN_AUTO_CK_ROW 8
/* auto's stop-row tolerance (marked faces left): measured so that 20-50% of the
   boards reaching the stop row pass (PROJECT_E555.md 5.9); border marks keep 4N. */
#define EXIN_AUTO_TOL1   4
#define EXIN_AUTO_TOL2   13
static int      g_exin_auto_pct[2] = {0, 0};   /* this configuration's vote shares, % */
static double   g_lambda_exin      = EXIN_LAMBDA_DEFAULT;  /* --lambda_exhaust_inner */
static int      g_exin_ck_row[EXIN_CK_MAX], g_exin_ck_tol[EXIN_CK_MAX];
static bool     g_exin_ck_f[EXIN_CK_MAX];    /* ROW:fK -- marked faces left, not the residual */
static int      g_exin_ck_n        = -1;    /* --exhaust_check entries; -1 = the default */
static bool     g_exin_ck_default  = false;  /* the checks are the mode's defaults */
static int      g_exin_tol[PUZZLE_SIDE + 1];
static bool     g_exin_f[PUZZLE_SIDE + 1];     /* the row's check counts marked faces left */
static int      g_exin_notop_row   = PUZZLE_SIDE + 1;   /* tops on this row earn nothing */
static bool     g_exin_bias        = false;  /* the bonus is on */
static uint32_t g_exin_mark        = 0;      /* this configuration's marked colours, INNER_IDX bits */
static uint32_t g_exin_dem_skip    = 0;      /* marked colours the closure's demand term leaves out */
/* --blackwood: a preset after Joshua Blackwood's record solver
   (github.com/jblackwood345/EternityII_Solver): his two inner colours marked,
   and default --exhaust_check rows that pull them down early, as his colour
   schedule does (bw_default_checks); see PROJECT_E555.md 5.9. */
static bool     g_blackwood        = false;
static bool     g_stop_row_set = false, g_end_dive_set = false, g_end_polish_set = false;
static bool     g_end_dive_bare = false;   /* --end_dive without a value */
#define BW_C1 14      /* E555 colours of his inner heuristic sides 10 and 16 */
#define BW_C2 22
static uint64_t g_exhaust_cfgs[MAX_EDGE_SIDE_COLOR + 1];  /* configs run, by colour used up (0 = plain) */
static int      g_exhaust_ok[MAX_EDGE_SIDE_COLOR];        /* colours that can be used up at all */
static int      g_exhaust_ok_n = 0;
static uint32_t g_samples          = 1;   /* --samples: random borders to try under --random_edges;
                                              0 = uncapped, run until --wall_time/--max_emitted stops you */
static double   g_config_time_sec  = 600.0;
static bool     g_time_auto        = false; /* --time_limit auto[,K]: the cap learns (ac_*) */
static double   g_time_K           = DEF_TIME_K;
static double   g_cfg_cap          = 0.0;   /* the cap the current configuration got */
static bool     g_cfg_reached      = false; /* it reached the backtrack (or stop) row */
static bool     g_cfg_capped       = false; /* the cap (not --wall_time) stopped it */
static double   g_t_start          = 0.0;   /* the run's start (omp_get_wtime) */
static uint64_t g_dive_cfg_undived = 0;     /* this configuration's boards the dives' deadline left undived */
static uint64_t g_undived_total    = 0;     /* ... and the run's */
static double   g_max_wall_sec     = 0.0;
/* The default caps keep a run that nobody bounded from filling the disk: a
   board line is ~2.1 KB, so 2M boards are ~4 GB per file. */
#define MAX_EMITTED_DEFAULT 2000000ULL
static uint64_t g_max_partials     = MAX_EMITTED_DEFAULT;   /* reported-board budget; 0 = unlimited */
/* --max_partials N (0 = off): its own cap on the partials written to the
   _partial*.csv files (under --end_dive, on the one-break boards dived), which
   --max_emitted then leaves out. Past it a partial is dropped
   (g_partial_dropped) and the backtracker stops looking for one-break rows
   (g_partials_full). */
static uint64_t g_partial_cap      = 0;     /* MAX_EMITTED_DEFAULT under --incomplete_top */
static bool     g_partial_cap_set  = false;
static uint64_t g_partial_dropped  = 0;
static int      g_partials_full    = 0;
/* The partials --max_emitted counts: all of them, or none under --max_partials. */
static inline uint64_t partials_in_budget(void);
static long     g_top_bottoms      = 10;    /* leading bottoms per border row (<1 = all) */
static long     g_top_columns      = 5;     /* leading left columns per bottom (<1 = all) */
/* Selection temperature for the border ranks themselves, the same Gumbel knob
   the beam rows use. 0 = off, i.e. the greedy head of the ranking as before. */
static double   g_tau_bottoms      = 0.0;
static double   g_tau_columns      = 0.0;
/* Abandon a bottom after this many consecutive columns that emitted nothing
   (0 = never bail, run all --top_columns). */
static uint32_t g_bail_columns     = 0;
static bool     g_seed_given       = false;  /* --rng_seed passed explicitly */
static uint64_t g_resume_sol_idx   = 0;
static uint32_t g_resume_bi = 0, g_resume_li = 0;
static bool     g_resume_active = false;

static const BottomOrder *g_cur_bottom = NULL;
static const LeftOrder   *g_cur_left   = NULL;
/* Wide enough that snprintf cannot truncate the longest id the sweep can build
   ("r<row>b<bottom>l<column>"), which -Wformat-truncation checks. */
static char     g_config_id_str[96] = "c0";

/* --exhaust_border_color: a random bottom for a frame colour drawn per bottom
   (g_exhaust_colour), kept only if a left column can then use the colour up.
   The colour is drawn from those that can be used up at all (decided once at
   startup); colour 2 is accepted only 1 time in 5, because on seed_Edge5 it
   admits just two corner placements and its borders repeat the same edge set.
   After EXHAUST_TRIES failed colours the bottom is a plain random one
   (g_exhaust_colour = 0), so sampling luck never stops a run. The colour stays
   set for every left column sampled for this bottom. */
#define EXHAUST_TRIES 4
/* --random_edges: repeated (bottom, column) draws tolerated before the exhaust
   colour is dropped for the bottom, or, with none to drop, the bottom is left. */
#define BORDER_REPEAT_TRIES 16
static bool sample_exhaust_bottom(RNG *rng, BottomOrder *bot) {
    for (int t = 0; t < EXHAUST_TRIES && g_exhaust_ok_n; t++) {
        int c;
        do c = g_exhaust_ok[rng_uniform(rng, (uint32_t)g_exhaust_ok_n)];
        while (c == 2 && rng_uniform(rng, 5) != 0);
        g_exhaust_colour = c;
        if (!sample_random_bottom(rng, g_tau_bottoms, bot)) continue;
        LeftOrder probe;
        if (sample_random_left(rng, g_tau_columns, bot, &probe)) return true;
    }
    g_exhaust_colour = 0;
    return sample_random_bottom(rng, g_tau_bottoms, bot);
}

/* A run code for a bare --prefix: 6 characters of [A-Z0-9] from the kernel's
   random source (clock and pid if that fails), never from the master RNG, so
   runs under --rng_seed stay reproducible. */
static void run_code(char out[7]) {
    static const char al[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    uint8_t b[6];
    if (getrandom(b, sizeof b, 0) != (ssize_t)sizeof b) {
        uint64_t x = (uint64_t)time(NULL) * 0x9E3779B97F4A7C15ULL ^ (uint64_t)getpid() << 17
                   ^ (uint64_t)clock();
        for (int k = 0; k < 6; k++) { x ^= x >> 29; x *= 0xBF58476D1CE4E5B9ULL; b[k] = (uint8_t)(x >> 56); }
    }
    for (int k = 0; k < 6; k++) out[k] = al[b[k] % 36];
    out[6] = '\0';
}

/* The name a written board carries in its first cell: the configuration id,
   behind the --prefix when one is set. */
static void set_board_id(void) {
    if (g_prefix[0]) snprintf(g_board_id_str, sizeof g_board_id_str, "%s_%s", g_prefix, g_config_id_str);
    else             snprintf(g_board_id_str, sizeof g_board_id_str, "%s", g_config_id_str);
}

/* Emit dedup table (open addressing, power-of-2; emission is serial). */
static uint64_t  *g_emit_htable = NULL;
static size_t     g_emit_htable_sz = 0, g_emit_count = 0;
static FILE      *g_completions_fp = NULL;
static uint64_t   g_solution_idx = 0;

/* --incomplete_top: stop-row boards that fill only part of the stop row. Two
   segments (A+B, A+C, B+C) go to <...>_partial.csv, segment B alone to
   <...>_partial_B.csv. Column 0 is always present. Under --backtrack_row the
   backtracker writes instead full stop rows with exactly one break (PART_BRK,
   in <...>_partial.csv); the beam then writes no partials of its own. */
static bool g_incomplete_top = false;
static inline bool beam_partials(void) { return g_incomplete_top && !g_backtrack_row; }
static inline bool bt_breaks(void)     { return g_incomplete_top && g_backtrack_row && !g_sb_K && !g_cb_C; }
/* Under --sideburns or --center_block the partials are instead stop-row boards
   whose top is filled only in part (PART_TOP). */
static inline bool top_partials(void)  { return g_incomplete_top && (g_sb_K || g_cb_C); }
/* --sideburns or --center_block: the stop-row boards' own search replaces the extension. */
static inline bool alt_ext(void)       { return g_sb_K || g_cb_C; }
/* The stop-row cells a one-break board's dedup keys cover: columns 1..15, or
   1..W under --backtrack_unlock_right (the stop row ends at column W). */
static inline int  brk_keys_n(void)     { return g_unlock_right ? g_last_inner : EDGE_LEN + 1; }

#define PARTMASK_B ((uint16_t)0x07C1u)  /* col 0 + cols 6..10 */
_Static_assert((ROWMASK_AB & PARTMASK_B) == PARTMASK_B
            && (ROWMASK_BC & PARTMASK_B) == PARTMASK_B, "B mask");

typedef enum { PART_AB = 0, PART_AC, PART_BC, PART_B, PART_BRK, PART_TOP, PART_N } PartialKind;
static const char *const g_part_name[PART_N] = { "AB", "AC", "BC", "B", "1brk", "top" };
/* PART_BRK and PART_TOP are never looked up by mask (partial_kind_from_mask
   finds AB..B first). */
static const uint16_t g_part_mask[PART_N] = {
    ROWMASK_AB, ROWMASK_AC, ROWMASK_BC, PARTMASK_B, ROWMASK_FULL, ROWMASK_FULL
};
enum { PFILE_TWO = 0, PFILE_B, PFILE_N };
static FILE *g_partial_fp[PFILE_N];
static inline int partial_file_of(PartialKind k) { return k == PART_B ? PFILE_B : PFILE_TWO; }

/* Partial dedup. Two partials of one kind are duplicates when the pieces below
   the stop row are the same SET (the parent's used mask) and their stop-row
   pieces differ in at most one cell (rotations ignored). Each partial with n
   occupied stop-row cells stores n keys, key i hashing everything but cell i;
   two sequences share a key iff their Hamming distance is <= 1. The key set
   lives for one border row. */
static uint64_t *g_pdedup = NULL;
static size_t    g_pdedup_sz = 0, g_pdedup_n = 0;

static size_t g_partial_count = 0;      /* this configuration, all kinds */
static size_t g_part_count[PART_N];     /* this configuration by kind */
static size_t g_partial_total = 0;      /* whole run, all kinds */
static inline uint64_t partials_in_budget(void) { return g_partial_cap ? 0 : (uint64_t)g_partial_total; }
/* Is --max_partials spent? Then the partial is dropped (counted). In the
   emission critical section or under g_bt.commit only. */
static inline bool partial_cap_drop(void) {
    if (!g_partial_cap || (uint64_t)g_partial_total < g_partial_cap) return false;
    g_partial_dropped++;
    __atomic_store_n(&g_partials_full, 1, __ATOMIC_RELAXED);
    return true;
}
static size_t g_part_total[PART_N];     /* whole run by kind */

static volatile sig_atomic_t g_stop = 0;
/* The first SIGINT/SIGTERM finishes the configuration and the summary; the
   second kills at once. */
static void handle_stop(int sig) { g_stop = 1; signal(sig, SIG_DFL); }

/* Run statistics for the end-of-run summary. */
static struct {
    uint64_t configs;
    uint64_t rows_advanced;
    uint64_t cands_total;
    uint64_t extinct_at[EDGE_LEN + 1];
    uint64_t row_attempts[EDGE_LEN + 1];
    uint64_t row_candidates[EDGE_LEN + 1];
    uint64_t row_retained[EDGE_LEN + 1];
    uint64_t row_selected[EDGE_LEN + 1];
    uint64_t reached_stop;
    uint64_t emitted_total;
    double   t_expand, t_select, t_mat, t_emit;
} g_stats;

static struct {
    uint64_t bottoms_ranked;
    uint64_t bottoms_no_clue_column;
    uint64_t columns_ordinary_viable;
    uint64_t columns_clue_compatible;
    uint64_t columns_run;
    uint64_t columns_repeated;      /* --random_edges: a run border drawn again */
    uint64_t plain_fallbacks;       /* ... so often the exhaust colour was dropped */
    uint64_t bottoms_left;          /* ... so often the bottom was abandoned */
    double   clue_seconds;
} g_border_stats;

/* Exact row-1 corner-clue compatibility, cached per ranked bottom and segment-A
   left color for the current border row.  -1 unknown, 0 impossible, 1 possible. */
static int8_t *g_corner_compat_cache = NULL;
static size_t  g_corner_compat_nb = 0;
static LeftOrder *g_left_filter_buf = NULL;
static size_t     g_left_filter_cap = 0;


/* --max_emitted budget: stop-row completions plus every --incomplete_top
   partial, i.e. every board written to disk. Checked after
   each stop-row emission and at each config boundary, so the beam in flight is
   always reported in full and the final count may exceed N by up to one
   configuration's reported output. Called from serial code only
   (g_partial_total is mutated inside the emission critical section).
   The announcement is deferred to _announce() so that it never lands ahead of
   the [sweep] line of the config that triggered it. */
static bool g_budget_hit = false;
static uint64_t dv_written_budget(void);
static uint64_t budget_count(void) {
    return dive_form() ? dv_written_budget() : g_stats.emitted_total + partials_in_budget();
}
static bool partials_budget_spent(void) {
    /* With --end_dive the budget caps the dived output: once it is spent the
       run ends at the next configuration, as nothing more would be written. */
    if (g_max_partials == 0 || g_stop) return false;
    if (budget_count() < g_max_partials) return false;
    g_budget_hit = true;
    g_stop = 1;
    return true;
}
static void partials_budget_announce(void) {
    if (!g_budget_hit) return;
    g_budget_hit = false;
    printf("[sweep] max_emitted reached (%" PRIu64 " boards %s).\n",
           budget_count(), dive_form() ? "written" : "reported");
    fflush(stdout);
}

/* -- Row schedules ----------------------------------------------------------- */

/* Effective beam width: base K below the expansion, K*E/2 one row before
   --beam_expand_row (never below K), K*E from there on. The steps set the
   absolute width, so the combined final expansion is exactly E. */
static uint32_t beam_eff_K(int row) {
    const uint32_t K = g_beam_width, E = g_beam_expand;
    if (E <= 1 || (uint32_t)row < g_beam_expand_row - 1) return K;
    if ((uint32_t)row == g_beam_expand_row - 1) {
        uint32_t half = (uint32_t)(((uint64_t)K * E) / 2);
        return half > K ? half : K;
    }
    return K * E;
}

/* The random selection band is FLAT: --frac_rand applies at every row. It used
   to taper to zero from --beam_expand_row on, which made sense when the band
   was 0.75 and the late rows needed protecting from it. At 0.10 the taper buys
   nothing and costs the late rows their only hedge against a biased objective.
   It is also very nearly a no-op either way: the band is split off inside
   select_beam, which only runs when the pool EXCEEDS the row width, and at the
   expanded rows it rarely does -- measured mean occupancy at row 8 was 700k of
   1.31M slots. Where selection does not bind, every candidate survives and the
   fraction is moot. Off by default: the lines of random picks were rarely
   picked on score again, and their roots gave a third of the fills (5.13). */

/* gumbel_noise() and gumbel_key() are shared with the border ranking and the
   side samplers -- see E555_database.h. */

/* Per-parent offspring cap in the score band: doubled once the beam widens, so
   successful parents can actually fill the extra slots (0 = uncapped). */
static uint32_t parent_cap_eff(int row) {
    if (g_parent_cap == 0) return 0;
    return (g_beam_expand > 1 && (uint32_t)row >= g_beam_expand_row - 1)
           ? g_parent_cap * 2 : g_parent_cap;
}

/* -- Board state operations ------------------------------------------------- */

/* Initialize a beam board to the bare border of (bottom, left) config. */
static void beam_init_border(BeamEntry *p, const BottomOrder *bot, const LeftOrder *lft) {
    memset(p, 0, sizeof *p);
    p->log_idx = UINT32_MAX;
    for (int k = 0; k < 4; k++) p->used[k] = bot->used[k] | lft->used[k];
    used_set(p->used, g_cTR.piece_id);          /* top-right corner: Stage C */

    for (int c = 0; c < PUZZLE_SIDE; c++) p->rtop[c] = (uint8_t)bot->rtop0[c];
    for (int c = 1; c <= EDGE_LEN; c++)         /* inner frontier (cols 1..14) */
        if (color_is_inner(p->rtop[c])) p->req_exposed[INNER_IDX(p->rtop[c])]++;

    if (!g_free_edges) {
        for (int r = 1; r <= EDGE_LEN; r++) {   /* left-column interfaces */
            int cr = lft->right[r];
            if (color_is_inner(cr)) p->req_exposed[INNER_IDX(cr)]++;
        }
        for (int t = 0; t < g_edge_term_count; t++) {  /* right-edge interfaces */
            int cl = g_edge_term[t].left;
            if (color_is_inner(cl)) p->req_exposed[INNER_IDX(cl)]++;
        }
        for (int c = COLOR_MIN; c <= COLOR_MAX; c++)
            p->req_exposed[INNER_IDX(c)] = (int16_t)(p->req_exposed[INNER_IDX(c)] + g_top_border_inner_count[c]);
    } else {
        /* Free mode owes exactly the same demands; only the bookkeeping differs.
           An edge piece carries ONE inner color, and in either remaining role --
           frame-right (inner side faces left) or frame-up (inner side faces down)
           -- it exposes exactly that one inner half-edge into the interior. So
           which unplaced edge becomes a right edge and which becomes a top border
           piece does not change the demand multiset at all, and free mode's
           demands are computable exactly without enumerating the split.

           The left column is placed but its inner sides face rows 1..14, so it
           still owes 14 interfaces -- placed is not the same as satisfied. The
           edge pool then covers every remaining right edge AND the whole top
           border in one used-tested loop (free mode puts all 56 non-corner edges
           in g_edge_term, and g_top_border_inner_count is all-zero here).

           Count at depth r: 14 frontier + (14-r) left + (28-r) unplaced edges
           = 56-2r, which is exactly what the fixed-mode branch above produces.
           Fixed mode is that same rule with the roles pre-assigned. */
        for (int r = 1; r <= EDGE_LEN; r++) {
            int cr = lft->right[r];
            if (color_is_inner(cr)) p->req_exposed[INNER_IDX(cr)]++;
        }
        for (int t = 0; t < g_edge_term_count; t++) {
            if (used_test(p->used, g_edge_term[t].piece_id)) continue;  /* already placed */
            int cl = g_edge_term[t].left;
            if (color_is_inner(cl)) p->req_exposed[INNER_IDX(cl)]++;
        }
    }
    /* Reserve every enabled clue piece. Two of the corner clues sit on row 13
       and are never placed, so holding them makes the free-demand accounting
       exact rather than optimistic. The pinned walk is exempt from this mask,
       so a clue can still be placed on its own cell. */
    for (int k = 0; k < CLUE_N; k++) {
        if ((k == 0) ? !(g_clue_mask & CLUE_CENTER) : !(g_clue_mask & CLUE_CORNERS)) continue;
        for (int o = 0; o < 4; o++)
            if (g_clue_orients & (1u << o)) used_set(p->used, g_clue[o][k].piece);
    }
}

/* --backtrack_unlock_right: commit only columns 1..W of a row. Columns W+1..15
   stay empty, so their tops keep the values below them (the row-0 tops under
   the band stay owed), the column-W piece's right face is owed to the band, and
   no right edge is taken: the edges given back stay owed through the pool count
   of beam_init_border. Every colour still moves by an even amount (that right
   face is consumed and owed at once), so parity_ok applies as it is. */
static void commit_row_narrow(BeamEntry *p, int row, const RowChoice *rc) {
    const int W = g_last_inner;
    for (int i = 0; i < W; i++) {
        const Oriented *o = &g_cat[rc->ci[i]];
        used_set(p->used, o->piece_id);
        p->color_consumed[INNER_IDX(o->top)]++;    p->color_consumed[INNER_IDX(o->right)]++;
        p->color_consumed[INNER_IDX(o->bottom)]++; p->color_consumed[INNER_IDX(o->left)]++;
        const int old_t = p->rtop[i + 1];
        if (color_is_inner(old_t)) p->req_exposed[INNER_IDX(old_t)]--;
        p->req_exposed[INNER_IDX(o->top)]++;
        p->rtop[i + 1] = o->top;
    }
    p->rtop[0] = g_cur_left->p[row]->top;
    p->req_exposed[INNER_IDX(g_cat[rc->ci[W - 1]].right)]++;
    {
        const int la = g_cur_left->right[row];     /* segment-A interface satisfied */
        if (color_is_inner(la)) p->req_exposed[INNER_IDX(la)]--;
    }
}

/* Commit one inner row (cols 1..15) into the board (counters + frontier only;
   the move itself is logged by the caller). */
static void commit_row(BeamEntry *p, int row, const RowChoice *rc) {
    const Oriented *term = &g_edge_term[rc->rterm];

    for (int i = 0; i < EDGE_LEN; i++) {
        const Oriented *o = &g_cat[rc->ci[i]];
        used_set(p->used, o->piece_id);
        p->color_consumed[INNER_IDX(o->top)]++;    p->color_consumed[INNER_IDX(o->right)]++;
        p->color_consumed[INNER_IDX(o->bottom)]++; p->color_consumed[INNER_IDX(o->left)]++;
    }
    used_set(p->used, term->piece_id);

    uint8_t new_top[PUZZLE_SIDE];
    new_top[0]  = g_cur_left->p[row]->top;        /* col 0 (edge-iface, reconstruction) */
    for (int i = 0; i < EDGE_LEN; i++) new_top[1+i] = g_cat[rc->ci[i]].top;
    new_top[15] = term->top;                       /* col 15 (edge-iface) */

    for (int c = 1; c < PUZZLE_SIDE; c++) {        /* frontier: cols 1..15 (col 0 edge) */
        int old_t = p->rtop[c], new_t = new_top[c];
        if (color_is_inner(old_t)) p->req_exposed[INNER_IDX(old_t)]--;
        if (color_is_inner(new_t)) p->req_exposed[INNER_IDX(new_t)]++;
    }
    for (int c = 0; c < PUZZLE_SIDE; c++) p->rtop[c] = new_top[c];

    {
        int la = g_cur_left->right[row];           /* segment-A interface satisfied */
        if (color_is_inner(la)) p->req_exposed[INNER_IDX(la)]--;
        int tl = term->left;                       /* right-edge interface satisfied */
        if (color_is_inner(tl)) p->req_exposed[INNER_IDX(tl)]--;
    }

}

/* A backtracker row: the whole row, or columns 1..W from the unlock row on. */
static inline void bt_commit(BeamEntry *p, int row, const RowChoice *rc) {
    if (unlock_narrow(row)) commit_row_narrow(p, row, rc);
    else                    commit_row(p, row, rc);
}

/* Color parity: every inner color's surplus must be non-negative, and even
   whenever the demand vector is complete. S_c counts the free half-edges of
   color c -- those not spoken for by any committed interface -- and they can
   only be spent pairing with EACH OTHER, so an odd S_c proves the board cannot
   complete. That holds under fixed edges and in free mode alike (see
   beam_init_border: the demands are exact there too). */
static bool parity_ok(const BeamEntry *p) {
    for (int c = COLOR_MIN; c <= COLOR_MAX; c++) {
        int S = g_inner_color_total[c] - p->color_consumed[INNER_IDX(c)] - p->req_exposed[INNER_IDX(c)];
        if (S < 0) return false;
        if (S & 1) return false;
    }
    return true;
}

/* parity_ok for a stop row with one break between colours a and b (the
   --incomplete_top boards of the backtracker): the broken joint spends one
   half-edge of each without pairing it, so S_a and S_b are odd and the rest of
   the board must break against them once more -- a single break overall is
   impossible. Every other colour is held to the usual rule. */
static bool parity_ok_break(const BeamEntry *p, int a, int b) {
    for (int c = COLOR_MIN; c <= COLOR_MAX; c++) {
        int S = g_inner_color_total[c] - p->color_consumed[INNER_IDX(c)] - p->req_exposed[INNER_IDX(c)];
        if (S < 0) return false;
        if ((S & 1) && c != a && c != b) return false;
    }
    return true;
}

/* -- --exhaust_inner_color --------------------------------------------------- */

/* Blackwood's idea in E555's terms: use a few inner colours up early, so the
   last rows have fewer colours to match. Here "used up" is complete: by the
   stop row S, no inner piece and no edge piece still carries a marked colour,
   so nothing above S -- the extension, the dives, the top border -- ever sees
   it.

   THE COLOURS. Of the 56 edge pieces, n_c show inner colour c inward. A
   border's DEFICIT in c, d_c = n_c - k_c, counts the c edges that are neither
   on the bottom row (cols 1..14) nor on the left column at or below S (rows
   1..S): they are left for the right column, which the beam fills up to S, so
   the deficit is what the beam still has to place there. A colour is ELIGIBLE
   when it has at least EXIN_MIN_EDGES edges (a colour with one or two is
   fully committed by chance too often to mean anything), none of them on the
   left column above S, none on the fixed top border (rotations mode) and none
   on a clue piece above S: any of those would keep it on the board above S.
   The N eligible colours whose commitment k_c = n_c - d_c is least likely
   by chance are marked -- smallest log P(K >= k_c), K hypergeometric over the
   edge pieces with 14 + S drawn, so 5 of 6 (p 0.056) beats 3 of 3 (0.083) --
   (ties by a
   hash of the master seed, the configuration and the colour, so a long run
   rotates through them). D_N, the sum of those N deficits, scores a border:
   0 means N colours fully committed to the bottom and left. Under
   --random_edges each bottom is drawn exactly as without the flag, and of
   K = (N+1)^3 left columns drawn for it (2 (N+1)^3 with --exhaust_border_color,
   whose lefts vary less) -- each the ordinary best of 32 walks
   under --tau_columns -- the one with the smallest sum of log p is kept, the first
   drawn on ties (exin_left_tries).

   THE RESIDUAL of a marked colour c, from the ledger, for the loose
   checkpoints of --exhaust_check below S:
       R_c = total_c - consumed_c   faces of c on unplaced inner pieces
       D_c = req_exposed_c          demands owed: the frontier tops, the left
                                    interfaces still to be met, the inner faces
                                    of the unplaced edges (fixed mode: right pool
                                    and top border)
       T_c = frontier tops of c over the block columns 1..W
       F_c = D_c - T_c              the frame's demand
       residual_c = R_c - F_c - Q_c = S_c + T_c - Q_c
   Each face the frame still shows is met by exactly one inner face, so F_c of
   the R_c faces are spoken for by the frame whatever happens (an edge piece's
   own face is not in R_c, which is why the factor is 1, not 2); Q_c are the
   faces of c on clue pieces still to be placed above the checkpoint, doubled
   when every neighbour of the clue lies above it too. What is left is the
   colour's free supply: faces that will have to meet another inner face.

   THE EXACT RULES (exin_ok), k the stop-row tolerance (--exhaust_check S:k,
   default 4N). At the stop row a board passes when at most k marked faces are
   left in all (sum over c of total_c - consumed_c). parity_ok has just shown
   S_c = R_c - D_c >= 0 with exact demands, and every marked edge still
   unplaced there -- in the right column or top above S, or on the left column
   above S -- owes one demand of its colour, so the face check alone already
   leaves at most k such edges; with k = 0, R_c = 0 forces D_c = 0: no edge,
   no left interface above S and no top of row S shows c (the edge check is
   kept there for k = 0 only, where it is implied, so the cut counts stay as
   they were). At every row r before it:
   - edge fit: the unplaced marked edges, all colours together (an edge has
     one inner face, so they compete for the same cells), must not exceed the
     right-column cells r+1..S plus k minus the marked edges on the left column
     above S -- at most S - r can still be placed, and each edge left above S,
     those on the left column included, owes its own demand, one of the k
     faces (the left column is in the used mask from the root, so those are
     not among the unplaced);
   - carriers: the unplaced inner pieces carrying a marked colour must fit in
     the 14 (S - r) inner cells of rows r+1..S, plus k (each piece left above S
     holds at least one of the k faces).
   A board that fails cannot pass the stop row, so dropping it in the
   exhaustive search changes no written board (in beam rows it frees a slot).
   Eligibility follows the same budget: a colour may have up to k edges on the
   left column above S (all N marked colours together at most k), since each
   stays above S and spends one of the k faces. */
#define EXIN_MIN_EDGES 3
#define EXIN_PHI_MAX 64
#define EXIN_W_CAP   4.0
#define EXIN_LOOK    32    /* B and C chains the window orders by marked faces */
#define EXIN_A_LOOK_MAX 1024  /* Scratch.a_ord */
static int      g_exin_n[NUM_INNER_COLORS];        /* edge pieces, inner face c */
static uint64_t g_exin_emask[NUM_INNER_COLORS][4]; /* ... as a piece mask */
static uint64_t g_exin_cmask[NUM_INNER_COLORS][4]; /* inner pieces with a face of c */
#define EXIN_LP_MAX 16
static double   g_exin_lp[NUM_INNER_COLORS][EXIN_LP_MAX + 1]; /* log P(K >= k), k committed */
static uint64_t g_exin_eall[4], g_exin_call[4];    /* this configuration's marked edges, carriers */
static int      g_exin_tolS = 0;                   /* marked faces allowed left at the stop row */
static bool     g_exin_no_edge = false;            /* E555_EXIN_NO_EDGE (gate only): no edge rule */
static int      g_exin_above = 0;                  /* marked edges on the left column above S */
#define EXIN_TOLS_MAX 32
#define EXIN_HB 128                                 /* --verbose histogram bins of the row checks */
#define EXIN_TOLS_OFF 1000                         /* no stop-row check: nothing is ever cut */
static inline bool exin_tolS_on(void) { return g_exin_tolS < EXIN_TOLS_OFF; }
static double   g_exin_phi[NUM_INNER_COLORS][EXIN_PHI_MAX];
/* Q_c by checkpoint row and clue frame (orientation + 1; [0] uncommitted: the
   most any enabled frame needs). */
static int8_t   g_exin_clue[PUZZLE_SIDE + 1][5][NUM_INNER_COLORS];
static uint32_t g_exin_static_out = 0;   /* never eligible: a clue above S carries it */
static int      g_exin_K = 0;            /* left columns drawn per border: exin_K(N) */
static inline int exin_K(uint32_t N) {
    const int c = (int)((N + 1) * (N + 1) * (N + 1)) * (g_unlock_right ? 3 : 1);
    return g_exhaust ? 2 * c : c;
}

enum { EXIN_CUT_EDGE, EXIN_CUT_CARRY, EXIN_CUT_RES, EXIN_CUT_EXACT, EXIN_CUTS };
_Static_assert(EXIN_HB == 128, "Scratch.exin_hl/hr in E555_beamer.h have 128 bins");
_Static_assert(EXIN_CUTS == 4, "Scratch.exin_cut in E555_beamer.h has 4 slots");
static struct {
    uint64_t marked[NUM_INNER_COLORS];             /* configurations per marked colour */
    uint64_t dn[5];                                /* configurations by D_N (4 = 4 or more) */
    uint64_t short_marks;                          /* configurations with fewer than N eligible */
    uint64_t bw_skipped;                           /* --blackwood: borders where c14/c22 cannot be used up */
    uint64_t auto_marked, auto_none;               /* auto: configurations marked; dead or no colour by row 4 */
    double   auto_share;                           /* auto: vote shares of the marks, summed */
    uint64_t ck_checked[PUZZLE_SIDE + 1], ck_cut[EXIN_CUTS][PUZZLE_SIDE + 1];
    uint64_t left_s[EXIN_TOLS_MAX + 1];            /* stop-row boards passing, by marked faces left */
    double   res_sum[PUZZLE_SIDE + 1];             /* survivors' mean marked residual, summed */
    /* --verbose: every board the row check sees, by marked faces left and by
       the worse marked colour's residual (EXIN_HB - 1 = that or more). */
    uint64_t hl[PUZZLE_SIDE + 1][EXIN_HB], hr[PUZZLE_SIDE + 1][EXIN_HB];
    uint64_t res_n[PUZZLE_SIDE + 1];
    /* E555_EXIN_PROBE=1: the picker probe and the bonus spread. */
    uint64_t probe_A, probe_B, probe_C;
    double   bon_sum[PUZZLE_SIDE + 1], bon_sq[PUZZLE_SIDE + 1], bon_n[PUZZLE_SIDE + 1];
} g_exin;
static bool g_exin_probe = false;

/* Startup: the edge table, the bonus potential and the clue needs. */
static void exin_init(void) {
    memset(g_exin_n, 0, sizeof g_exin_n);
    memset(g_exin_emask, 0, sizeof g_exin_emask);
    memset(g_exin_cmask, 0, sizeof g_exin_cmask);
    for (int pc = 0; pc < NUM_PIECES; pc++) {
        const int f[4] = { g_seed_top[pc], g_seed_right[pc], g_seed_bottom[pc], g_seed_left[pc] };
        int grey = -1, ng = 0;
        for (int d = 0; d < 4; d++) if (f[d] == 0) { grey = d; ng++; }
        if (ng == 0) {                               /* an inner piece: a carrier of its colours */
            for (int d = 0; d < 4; d++)
                if (color_is_inner(f[d])) g_exin_cmask[INNER_IDX(f[d])][pc >> 6] |= piece_bit((uint16_t)pc);
            continue;
        }
        if (ng != 1) continue;                       /* a corner */
        const int in = f[(grey + 2) & 3];
        if (!color_is_inner(in)) continue;
        g_exin_n[INNER_IDX(in)]++;
        g_exin_emask[INNER_IDX(in)][pc >> 6] |= piece_bit((uint16_t)pc);
    }
    {   /* log P(K >= k): K ~ hypergeometric, E edge pieces, n_c of colour c,
           D = 14 + S of them on the bottom row (cols 1..14) and the left
           column (rows 1..S). */
        int E = 0;
        for (int ci = 0; ci < NUM_INNER_COLORS; ci++) E += g_exin_n[ci];
        const int D = EDGE_LEN + (int)g_stop_row < E ? EDGE_LEN + (int)g_stop_row : E;
        #define LC(a, b) (lgamma((double)(a) + 1) - lgamma((double)(b) + 1) - lgamma((double)((a) - (b)) + 1))
        for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
            const int n = g_exin_n[ci];
            for (int k = 0; k <= EXIN_LP_MAX; k++) {
                double p = 0.0;
                for (int j = k; j <= n && j <= D; j++)
                    if (D - j <= E - n) p += exp(LC(n, j) + LC(E - n, D - j) - LC(E, D));
                g_exin_lp[ci][k] = p > 0.0 ? log(p) : -1e9;
            }
        }
        #undef LC
    }
    printf("[cfg] exhaust_inner: edge pieces by inner colour n_c:");
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) printf(" c%d=%d", COLOR_MIN + ci, g_exin_n[ci]);
    printf(" (marked only with n_c >= %d)\n", EXIN_MIN_EDGES);
    /* Phi_c(R) = sum_{r=R+1..T} min(cap, T/r): the bonus of a board with R faces
       of c left, so that the face taking the supply from r to r-1 earns
       min(cap, T/r) -- more as the colour runs low. A state, not a step, so
       boards with different pasts compare fairly in one pool. */
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
        int T = g_inner_color_total[COLOR_MIN + ci];
        if (T >= EXIN_PHI_MAX) T = EXIN_PHI_MAX - 1;
        g_exin_phi[ci][T] = 0.0;
        for (int R = T - 1; R >= 0; R--) {
            const double w = (double)T / (double)(R + 1);
            g_exin_phi[ci][R] = g_exin_phi[ci][R + 1] + (w < EXIN_W_CAP ? w : EXIN_W_CAP);
        }
        for (int R = T + 1; R < EXIN_PHI_MAX; R++) g_exin_phi[ci][R] = 0.0;
    }
    memset(g_exin_clue, 0, sizeof g_exin_clue);
    for (int row = 1; row <= PUZZLE_SIDE; row++)
        for (int o = 0; o < 4; o++) {
            if (!(g_clue_orients & (1u << o))) continue;
            for (int k = 0; k < CLUE_N; k++) {
                if ((k == 0) ? !(g_clue_mask & CLUE_CENTER) : !(g_clue_mask & CLUE_CORNERS)) continue;
                if ((int)g_clue[o][k].row <= row) continue;
                const int pc = g_clue[o][k].piece, mult = (int)g_clue[o][k].row > row + 1 ? 2 : 1;
                const int f[4] = { g_seed_top[pc], g_seed_right[pc], g_seed_bottom[pc], g_seed_left[pc] };
                for (int d = 0; d < 4; d++)
                    if (color_is_inner(f[d])) g_exin_clue[row][o + 1][INNER_IDX(f[d])] += (int8_t)mult;
            }
            for (int ci = 0; ci < NUM_INNER_COLORS; ci++)
                if (g_exin_clue[row][o + 1][ci] > g_exin_clue[row][0][ci])
                    g_exin_clue[row][0][ci] = g_exin_clue[row][o + 1][ci];
        }
    g_exin_static_out = 0;
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++)
        if (g_exin_n[ci] < EXIN_MIN_EDGES || g_exin_clue[g_stop_row][0][ci] > 0) g_exin_static_out |= 1u << ci;
    /* --blackwood fixes its colours whatever the clues: a clue above S that
       carries one keeps that face (and its neighbour's) above S, which the
       stop-row tolerance must allow (checked at startup). */
    if (g_blackwood) g_exin_static_out &= ~((1u << INNER_IDX(BW_C1)) | (1u << INNER_IDX(BW_C2)));
    g_exin_probe = getenv("E555_EXIN_PROBE") != NULL;
    g_exin_no_edge = getenv("E555_EXIN_NO_EDGE") != NULL;
}

/* The marked edges of colour ci that stay off the board at the stop row, each
   holding one of the k faces: those on the left column above S -- and under
   --backtrack_unlock_right, whose right column is given back, every edge off
   the bottom row and the left column up to S (the deficit, which counts the
   former too). */
static inline int exin_stay(const int d[NUM_INNER_COLORS], const int a[NUM_INNER_COLORS], int ci) {
    return g_unlock_right ? d[ci] : a[ci];
}

/* A border's deficits d[c] and its eligible colours (INNER_IDX bits). */
static uint32_t exin_deficits(const BottomOrder *bot, const LeftOrder *lft, int d[NUM_INNER_COLORS],
                              int a[NUM_INNER_COLORS]) {
    uint32_t out = g_exin_static_out;
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) { d[ci] = g_exin_n[ci]; a[ci] = 0; }
    for (int c = 1; c <= EDGE_LEN; c++)
        if (color_is_inner(bot->rtop0[c])) d[INNER_IDX(bot->rtop0[c])]--;
    for (int r = 1; r <= EDGE_LEN; r++) {
        const int c = lft->right[r];
        if (!color_is_inner(c)) continue;
        if (r <= (int)g_stop_row) d[INNER_IDX(c)]--;
        else a[INNER_IDX(c)]++;                    /* on the left column above S */
    }
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++)
        if (exin_stay(d, a, ci) > g_exin_tolS) out |= 1u << ci;   /* more than the stop-row budget */
    if (!g_free_edges)                             /* fixed mode: on the top border */
        for (int c = COLOR_MIN; c <= COLOR_MAX; c++)
            if (g_top_border_inner_count[c] > 0) out |= 1u << INNER_IDX(c);
    uint32_t ok = 0;
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++)
        if (g_exin_n[ci] > 0 && !(out >> ci & 1u)) ok |= 1u << ci;
    return ok;
}

/* The N eligible colours least likely committed by chance: smallest
   log P(K >= n_c - d_c) (ties by tb, larger first when given, else by colour
   index), into *mark. Returns the sum of their log p, plus 1000 per colour
   short of N (smaller is better); *dn gets D_N, their deficit sum. */
static inline double exin_lp(const int d[NUM_INNER_COLORS], int ci) {
    int k = g_exin_n[ci] - d[ci];
    if (k < 0) k = 0;
    return g_exin_lp[ci][k < EXIN_LP_MAX ? k : EXIN_LP_MAX];
}
static double exin_pick(const int d[NUM_INNER_COLORS], const int a[NUM_INNER_COLORS], uint32_t ok,
                        const uint64_t *tb, uint32_t *mark, int *dn) {
    uint32_t m = 0;
    double sc = 0.0;
    int dsum = 0, above = 0;      /* above: marked edges on the left column above S */
    if (g_blackwood) {            /* the marks are fixed: score those two */
        const int fx[2] = { INNER_IDX(BW_C1), INNER_IDX(BW_C2) };
        for (int q = 0; q < 2; q++) {
            const int ci = fx[q];
            if (!(ok >> ci & 1u) || above + exin_stay(d, a, ci) > g_exin_tolS) { sc += 1000.0; dsum += 100; }
            else { sc += exin_lp(d, ci); dsum += d[ci] - a[ci]; }
            above += exin_stay(d, a, ci);
            m |= 1u << ci;
        }
        if (mark) *mark = m;
        if (dn) *dn = dsum;
        return sc;
    }
    for (uint32_t k = 0; k < g_exhaust_inner; k++) {
        int best = -1;
        for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
            if (!(ok >> ci & 1u) || (m >> ci & 1u) || above + exin_stay(d, a, ci) > g_exin_tolS) continue;
            if (best < 0) { best = ci; continue; }
            const double a = exin_lp(d, ci), b = exin_lp(d, best);
            if (a < b || (a == b && tb && tb[ci] > tb[best])) best = ci;
        }
        if (best < 0) { sc += 1000.0; dsum += 100; continue; }
        m |= 1u << best;
        sc += exin_lp(d, best);
        dsum += d[best] - a[best];    /* the edges left for the right column */
        above += exin_stay(d, a, best);
    }
    if (mark) *mark = m;
    if (dn) *dn = dsum;
    return sc;
}

/* A drawn border's score (smaller is better) and its D_N. */
static inline double exin_score(const BottomOrder *bot, const LeftOrder *lft, int *dn) {
    int d[NUM_INNER_COLORS], a[NUM_INNER_COLORS];
    const uint32_t ok = exin_deficits(bot, lft, d, a);
    return exin_pick(d, a, ok, NULL, NULL, dn);
}

/* Configuration start: mark the N eligible colours least likely committed by chance. */
static bool clue_row_pinned(int row);
static void exin_apply_marks(void) {
    g_exin_dem_skip = g_exin_bias ? g_exin_mark : 0;
    memset(g_exin_eall, 0, sizeof g_exin_eall);
    memset(g_exin_call, 0, sizeof g_exin_call);
    for (uint32_t m = g_exin_mark; m; m &= m - 1) {
        const int ci = __builtin_ctz(m);
        g_exin.marked[ci]++;
        for (int k = 0; k < 4; k++) { g_exin_eall[k] |= g_exin_emask[ci][k]; g_exin_call[k] |= g_exin_cmask[ci][k]; }
    }
}
static void exin_mark(uint64_t cfg_hash) {
    if (g_exin_auto) {          /* nothing marked until the vote after row EXIN_AUTO_ROW */
        g_exin_mark = 0; g_exin_above = 0;
        g_exin_auto_pct[0] = g_exin_auto_pct[1] = 0;
        exin_apply_marks();
        return;
    }
    int d[NUM_INNER_COLORS], a[NUM_INNER_COLORS];
    const uint32_t ok = exin_deficits(g_cur_bottom, g_cur_left, d, a);
    uint64_t tb[NUM_INNER_COLORS];
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) tb[ci] = splitmix64(cfg_hash ^ (0xE71Bull * (uint64_t)(ci + 1)));
    int dn;
    (void)exin_pick(d, a, ok, tb, &g_exin_mark, &dn);
    g_exin_above = 0;
    for (uint32_t m = g_exin_mark; m; m &= m - 1) g_exin_above += a[__builtin_ctz(m)];
    if (dn >= 100) g_exin.short_marks++;
    g_exin.dn[dn % 100 < 4 ? dn % 100 : 4]++;
    exin_apply_marks();
}

/* auto1/auto2, once row EXIN_AUTO_ROW is the beam: every board votes for its N
   eligible colours (exin_deficits: the left column above S, a clue above S and
   a fixed top border rule colours out, as for border marks) with the fewest
   faces left, R_c = total_c - consumed_c (ties by colour index); the N colours
   with the most votes are marked (ties by a hash of the configuration), within
   the stop-row budget for edges left on the left column above S. From the next
   row on the rules, the bias and the colour-first candidates act on them. */
static void exin_auto_mark(const BeamEntry *beam, uint32_t n, uint64_t cfg_hash) {
    int d[NUM_INNER_COLORS], a[NUM_INNER_COLORS];
    const uint32_t ok = exin_deficits(g_cur_bottom, g_cur_left, d, a);
    uint64_t votes[NUM_INNER_COLORS] = {0};
    for (uint32_t b = 0; b < n; b++) {
        uint32_t took = 0;
        for (uint32_t k = 0; k < g_exhaust_inner; k++) {
            int best = -1, bestR = INT_MAX;
            for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
                if (!(ok >> ci & 1u) || (took >> ci & 1u)) continue;
                const int R = g_inner_color_total[COLOR_MIN + ci] - beam[b].color_consumed[ci];
                if (R < bestR) { bestR = R; best = ci; }
            }
            if (best < 0) break;
            took |= 1u << best;
            votes[best]++;
        }
    }
    uint32_t m = 0;
    int above = 0, dsum = 0, short_n = 0;
    double share = 0.0;
    for (uint32_t k = 0; k < g_exhaust_inner; k++) {
        int best = -1;
        uint64_t best_tb = 0;
        for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
            if (!votes[ci] || (m >> ci & 1u) || above + exin_stay(d, a, ci) > g_exin_tolS) continue;
            const uint64_t tb = splitmix64(cfg_hash ^ (0xE71Bull * (uint64_t)(ci + 1)));
            if (best < 0 || votes[ci] > votes[best] || (votes[ci] == votes[best] && tb > best_tb)) {
                best = ci; best_tb = tb;
            }
        }
        if (best < 0) { short_n++; continue; }
        m |= 1u << best;
        above += exin_stay(d, a, best);
        dsum += d[best] - a[best];
        g_exin_auto_pct[k < 2 ? k : 1] = n ? (int)(100.0 * (double)votes[best] / (double)n + 0.5) : 0;
        share += n ? (double)votes[best] / (double)n : 0.0;
    }
    g_exin_mark = m;
    g_exin_above = above;
    if (!m) { g_exin.auto_none++; return; }
    if (short_n) g_exin.short_marks++;
    g_exin.dn[dsum < 4 ? dsum : 4]++;
    g_exin.auto_marked++;
    g_exin.auto_share += share / (double)__builtin_popcount(m);
    exin_apply_marks();
}

/* Faces of colour ci among the block frontier tops, columns 1..W. */
static inline int exin_tops(const BeamEntry *t, int ci, int W) {
    const int c = COLOR_MIN + ci;
    int n = 0;
    for (int k = 1; k <= W; k++) n += t->rtop[k] == c;
    return n;
}

static inline int exin_residual(const BeamEntry *t, int ci, int W, int row) {
    const int R = g_inner_color_total[COLOR_MIN + ci] - t->color_consumed[ci];
    const int F = t->req_exposed[ci] - exin_tops(t, ci, W);
    const int o = ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) + 1 : 0;
    return R - F - g_exin_clue[row][o][ci];
}

/* The largest residual of the marked colours, and their mean. */
static inline int exin_worst(const BeamEntry *t, int W, int row, double *mean) {
    int worst = INT_MIN, sum = 0, n = 0;
    for (uint32_t m = g_exin_mark; m; m &= m - 1) {
        const int v = exin_residual(t, __builtin_ctz(m), W, row);
        if (v > worst) worst = v;
        sum += v; n++;
    }
    if (mean) *mean = n ? (double)sum / n : 0.0;
    return n ? worst : 0;
}

/* A board that has completed `row`: -1 if it may go on, else the rule that
   drops it (EXIN_CUT_*). The edge fit and the stop-row rule are exact; the
   residual tolerances of --exhaust_check are the loose, heuristic part. */
static inline int exin_left4(const uint64_t m[4], const BeamEntry *t) {
    return __builtin_popcountll(m[0] & ~t->used[0]) + __builtin_popcountll(m[1] & ~t->used[1])
         + __builtin_popcountll(m[2] & ~t->used[2]) + __builtin_popcountll(m[3] & ~t->used[3]);
}
static inline int exin_faces_left(const BeamEntry *t) {
    int left = 0;
    for (uint32_t m = g_exin_mark; m; m &= m - 1) {
        const int ci = __builtin_ctz(m);
        left += g_inner_color_total[COLOR_MIN + ci] - t->color_consumed[ci];
    }
    return left;
}
static inline int exin_bin(int v) { return v < 0 ? 0 : v < EXIN_HB ? v : EXIN_HB - 1; }
/* hl, hr: this row's histograms under --verbose (NULL otherwise). */
static inline int exin_ok(const BeamEntry *t, int W, int row, uint64_t *hl, uint64_t *hr) {
    const int S = (int)g_stop_row;
    if (!g_exin_no_edge && !g_unlock_right) {     /* unlock: the border budget instead (exin_stay) */
        const int e = exin_left4(g_exin_eall, t);
        if (row < S ? e > S - row + g_exin_tolS - g_exin_above : (!g_exin_tolS && e > 0)) return EXIN_CUT_EDGE;
    }
    if (row >= S) {
        const int left = exin_faces_left(t);
        if (hl) hl[exin_bin(left)]++;
        if (left > g_exin_tolS) return EXIN_CUT_EXACT;
        #pragma omp atomic
        g_exin.left_s[left < EXIN_TOLS_MAX ? left : EXIN_TOLS_MAX]++;
        return -1;
    }
    int cells = 0;                            /* inner cells rows row+1..S still fill */
    for (int r = row + 1; r <= S; r++) cells += last_inner(r);
    if (exin_left4(g_exin_call, t) > cells + g_exin_tolS) return EXIN_CUT_CARRY;
    const int tol = g_exin_tol[row];
    const bool f = g_exin_f[row];
    const int left = hl || (tol >= 0 && f) ? exin_faces_left(t) : 0;
    const int res = hr || (tol >= 0 && !f) ? exin_worst(t, W, row, NULL) : 0;
    if (hl) { hl[exin_bin(left)]++; hr[exin_bin(res)]++; }
    if (tol >= 0 && (f ? left : res) > tol) return EXIN_CUT_RES;
    return -1;
}

/* The bias: lambda * u_row * sum over the marked colours of Phi_c(R'), R' the
   faces left -- counting the stop row's tops as not yet placed, since a top of
   c there can never pass. The right edge counts through its joint: the
   column-14 piece's right face, which is in R. */
static inline double exin_bonus(const BeamEntry *t, int row) {
    double b = 0.0;
    for (uint32_t m = g_exin_mark; m; m &= m - 1) {
        const int ci = __builtin_ctz(m);
        int R = g_inner_color_total[COLOR_MIN + ci] - t->color_consumed[ci];
        if (row >= g_exin_notop_row) R += exin_tops(t, ci, EDGE_LEN);
        if (R < 0) R = 0;
        if (R >= EXIN_PHI_MAX) R = EXIN_PHI_MAX - 1;
        b += g_exin_phi[ci][R];
    }
    if (g_exin_probe && row >= 0 && row <= PUZZLE_SIDE) {
        #pragma omp atomic
        g_exin.bon_sum[row] += b;
        #pragma omp atomic
        g_exin.bon_sq[row] += b * b;
        #pragma omp atomic
        g_exin.bon_n[row] += 1.0;
    }
    return b;
}

/* A beam child (full width: W = 14). */
static bool exin_child_ok(const BeamEntry *t, int row, Scratch *sc) {
    sc->exin_checked++;
    const int why = exin_ok(t, EDGE_LEN, row, g_verbose ? sc->exin_hl : NULL, g_verbose ? sc->exin_hr : NULL);
    if (why < 0) return true;
    sc->exin_cut[why]++;
    return false;
}

/* Marked faces of an oriented catalog piece (the picker probe). */
static inline int exin_faces(const Oriented *o) {
    return (int)((g_exin_mark >> INNER_IDX(o->top)) & 1u) + (int)((g_exin_mark >> INNER_IDX(o->right)) & 1u)
         + (int)((g_exin_mark >> INNER_IDX(o->bottom)) & 1u) + (int)((g_exin_mark >> INNER_IDX(o->left)) & 1u);
}

/* --random_edges: keep a drawn left column. sample_random_left publishes into
   static storage that the next draw overwrites, so the pieces are copied here
   and the pointers moved to the copy; its corners (g_cBL below, g_cTL above)
   come from the bottom and are the same for every left drawn for it. */
static Oriented g_exin_left_store[PUZZLE_SIDE];
static void exin_keep_left(const LeftOrder *src, LeftOrder *dst) {
    *dst = *src;
    for (int r = 1; r < PUZZLE_SIDE - 1; r++) {
        g_exin_left_store[r] = *src->p[r];
        dst->p[r] = &g_exin_left_store[r];
    }
}

/* E555_EXIN_MEASURE=K: on K bottoms drawn as in a run, the distribution of D_N
   for one left column (plain) and for the best of exin_K(N) (as the run picks),
   N = 1..4, then exit. Repeats and row-1 checks are left out. */
static void exin_measure(RNG *rng, long K) {
    uint64_t pl[5][5] = {{0}}, bk[5][5] = {{0}}, got = 0;
    BottomOrder bot; LeftOrder lft;
    const uint32_t saveN = g_exhaust_inner;
    for (long i = 0; i < K; i++) {
        if (!(g_exhaust ? sample_exhaust_bottom(rng, &bot) : sample_random_bottom(rng, g_tau_bottoms, &bot))) continue;
        got++;
        for (uint32_t N = 1; N <= 4; N++) {
            g_exhaust_inner = N;
            int best = INT_MAX;
            double best_sc = DBL_MAX;
            for (int k = 0; k < exin_K(N); k++) {
                if (!sample_random_left(rng, g_tau_columns, &bot, &lft)) break;
                int dn;
                const double sc = exin_score(&bot, &lft, &dn);
                if (k == 0) pl[N][dn < 4 ? dn : 4]++;
                if (sc < best_sc) { best_sc = sc; best = dn; }
            }
            if (best != INT_MAX) bk[N][best < 4 ? best : 4]++;
        }
    }
    g_exhaust_inner = saveN;
    printf("[measure] %" PRIu64 " bottoms%s: D_N (marked edges left for the right column), one left vs "
           "the best of K\n", got, g_exhaust ? " (--exhaust_border_color)" : "");
    for (int N = 1; N <= 4; N++) {
        printf("[measure]   N=%d  plain:", N);
        for (int d = 0; d < 5; d++) printf(" %s%d %4.1f%%", d == 4 ? ">=" : "", d, got ? 100.0 * pl[N][d] / got : 0.0);
        printf("   best of %d:", exin_K(N));
        for (int d = 0; d < 5; d++) printf(" %s%d %4.1f%%", d == 4 ? ">=" : "", d, got ? 100.0 * bk[N][d] / got : 0.0);
        printf("\n");
    }
    fflush(stdout);
    exit(0);
}

/* -- Emit ------------------------------------------------------------------- */

static void htable_grow(void) {
    size_t new_sz = g_emit_htable_sz * 2;
    uint64_t *nt = xmalloc(new_sz * sizeof(uint64_t));
    memset(nt, 0, new_sz * sizeof(uint64_t));
    for (size_t i = 0; i < g_emit_htable_sz; i++) {
        uint64_t k = g_emit_htable[i];
        if (!k) continue;
        size_t h = k & (new_sz - 1);
        while (nt[h]) h = (h + 1) & (new_sz - 1);
        nt[h] = k;
    }
    free(g_emit_htable); g_emit_htable = nt; g_emit_htable_sz = new_sz;
}
static bool htable_insert(uint64_t key) {
    if (!key) key = 1;
    size_t h = key & (g_emit_htable_sz - 1);
    while (g_emit_htable[h]) {
        if (g_emit_htable[h] == key) return false;
        h = (h + 1) & (g_emit_htable_sz - 1);
    }
    g_emit_htable[h] = key; g_emit_count++;
    if (g_emit_count * 2 > g_emit_htable_sz) htable_grow();
    return true;
}
static void htable_init(void) {
    size_t sz = 1u << 16;
    if (g_emit_htable) free(g_emit_htable);
    g_emit_htable = xmalloc(sz * sizeof(uint64_t));
    memset(g_emit_htable, 0, sz * sizeof(uint64_t));
    g_emit_htable_sz = sz; g_emit_count = 0;
}

/* --random_edges: every (bottom, left column) pair run so far, keyed by
   border_key, so that a run never searches the same border twice. */
static uint64_t *g_border_seen = NULL;
static size_t    g_border_seen_sz = 0, g_border_seen_n = 0;

static uint64_t border_key(const BottomOrder *b, const LeftOrder *l) {
    uint64_t h = 0xB0DE5EE4C0FFEE77ULL;
    for (int i = 0; i < PUZZLE_SIDE; i++)
        h = splitmix64(h ^ ((uint64_t)b->p[i]->piece_id << 2 | b->p[i]->rotation));
    for (int i = 0; i < PUZZLE_SIDE; i++)
        h = splitmix64(h ^ ((uint64_t)l->p[i]->piece_id << 2 | l->p[i]->rotation) ^ 0x10000);
    return h ? h : 1;
}
static bool border_seen(uint64_t k) {
    if (!g_border_seen_sz) return false;
    size_t h = (size_t)k & (g_border_seen_sz - 1);
    while (g_border_seen[h]) {
        if (g_border_seen[h] == k) return true;
        h = (h + 1) & (g_border_seen_sz - 1);
    }
    return false;
}
static void border_seen_add(uint64_t k) {
    if ((g_border_seen_n + 1) * 2 > g_border_seen_sz) {
        size_t nsz = g_border_seen_sz ? g_border_seen_sz * 2 : 1024;
        uint64_t *nt = xmalloc(nsz * sizeof(uint64_t));
        memset(nt, 0, nsz * sizeof(uint64_t));
        for (size_t i = 0; i < g_border_seen_sz; i++) {
            uint64_t x = g_border_seen[i];
            if (!x) continue;
            size_t h = (size_t)x & (nsz - 1);
            while (nt[h]) h = (h + 1) & (nsz - 1);
            nt[h] = x;
        }
        free(g_border_seen); g_border_seen = nt; g_border_seen_sz = nsz;
    }
    size_t h = (size_t)k & (g_border_seen_sz - 1);
    while (g_border_seen[h]) {
        if (g_border_seen[h] == k) return;
        h = (h + 1) & (g_border_seen_sz - 1);
    }
    g_border_seen[h] = k; g_border_seen_n++;
}

static bool pdedup_has(uint64_t k) {
    size_t h = (size_t)k & (g_pdedup_sz - 1);
    while (g_pdedup[h]) {
        if (g_pdedup[h] == k) return true;
        h = (h + 1) & (g_pdedup_sz - 1);
    }
    return false;
}

static void pdedup_put(uint64_t k) {
    size_t h = (size_t)k & (g_pdedup_sz - 1);
    while (g_pdedup[h]) {
        if (g_pdedup[h] == k) return;
        h = (h + 1) & (g_pdedup_sz - 1);
    }
    g_pdedup[h] = k;
    g_pdedup_n++;
}

static void pdedup_grow(void) {
    uint64_t *old = g_pdedup; size_t old_sz = g_pdedup_sz;
    g_pdedup_sz <<= 1;
    g_pdedup = xmalloc(g_pdedup_sz * sizeof *g_pdedup);
    memset(g_pdedup, 0, g_pdedup_sz * sizeof *g_pdedup);
    g_pdedup_n = 0;
    for (size_t i = 0; i < old_sz; i++) if (old[i]) pdedup_put(old[i]);
    free(old);
}

/* The n masked keys of one partial. Cell contributions are summed, so masking
   cell i is a subtraction. 0 marks an empty slot and is never a key. */
static void partial_keys(const uint64_t used[4], PartialKind kind, int orient,
                         const uint16_t *seq, int n, uint64_t *keys) {
    uint64_t base = splitmix64(0x5A17D3D0C0FFEE11ULL ^ (uint64_t)kind
                               ^ ((uint64_t)(orient + 2) << 8));
    for (int k = 0; k < 4; k++) base = splitmix64(base ^ used[k]);
    uint64_t part[PUZZLE_SIDE], sum = 0;
    for (int i = 0; i < n; i++) {
        part[i] = splitmix64(((uint64_t)i << 16) ^ seq[i] ^ 0x9E3779B97F4A7C15ULL);
        sum += part[i];
    }
    for (int i = 0; i < n; i++) {
        uint64_t k = splitmix64(base ^ (sum - part[i]) ^ (uint64_t)i);
        keys[i] = k ? k : 1;
    }
}

/* True, and the keys are recorded, iff no earlier partial is a duplicate.
   Called inside the e555_incomplete critical section. */
static bool partial_dedup_accept(const uint64_t *keys, int n) {
    for (int i = 0; i < n; i++) if (pdedup_has(keys[i])) return false;
    while ((g_pdedup_n + (size_t)n) * 2 > g_pdedup_sz) pdedup_grow();
    for (int i = 0; i < n; i++) pdedup_put(keys[i]);
    return true;
}

static void partial_dedup_init(void) {
    free(g_pdedup);
    g_pdedup_sz = (size_t)1 << 16;
    g_pdedup = xmalloc(g_pdedup_sz * sizeof *g_pdedup);
    memset(g_pdedup, 0, g_pdedup_sz * sizeof *g_pdedup);
    g_pdedup_n = 0;
    g_partial_count = 0;
    memset(g_part_count, 0, sizeof g_part_count);
}

static void partial_config_reset(void) {
    g_partial_count = 0;
    memset(g_part_count, 0, sizeof g_part_count);
}

static PartialKind partial_kind_from_mask(uint16_t colmask) {
    for (int k = 0; k < PART_N; k++)
        if (g_part_mask[k] == colmask) return (PartialKind)k;
    fatal("internal: unknown partial mask 0x%04x", (unsigned)colmask);
    return PART_AB;
}

/* Reconstruct the move log of a beam board by walking its ancestry chain
   backwards; fills rows[1..p->depth] (rows[0] is the border, not stored). */
static void collect_rows(const BeamCtx *ctx, const BeamEntry *p, RowChoice rows[EDGE_LEN]) {
    uint32_t li = p->log_idx;
    for (int r = p->depth; r >= 1; r--) {
        rows[r] = ctx->log[r][li].mv;
        li = ctx->log[r][li].parent_log;
    }
}

/* Resolve the placed piece at (r,c): bottom row from the config's bottom order,
   col 0 from the config's left column, col 15 from the committed right edge,
   otherwise the committed inner piece. */
static inline void board_cell(const RowChoice rows[EDGE_LEN], int r, int c,
                              uint16_t *pid, uint8_t *rot) {
    const Oriented *o;
    if (r == 0)                      o = g_cur_bottom->p[c];
    else if (c == 0)                 o = g_cur_left->p[r];
    else if (c == PUZZLE_SIDE - 1)   o = &g_edge_term[rows[r].rterm];
    else                             o = &g_cat[rows[r].ci[c - 1]];
    *pid = o->piece_id; *rot = o->rotation;
}

static uint64_t board_fingerprint(const RowChoice rows[EDGE_LEN], int depth) {
    const uint64_t prime = 1099511628211ULL;
    uint64_t fp = 14695981039346656037ULL;
    for (int r = 0; r <= depth; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!((block_mask(r) >> c) & 1u)) continue;  /* a band column: never read */
            uint16_t pid; uint8_t rot; board_cell(rows, r, c, &pid, &rot);
            fp ^= pid; fp *= prime; fp ^= rot; fp *= prime;
        }
    return fp ? fp : 1;
}

/* -- Emission line formatting ------------------------------------------------ */

/* Longest tail an emitted line can carry: 256 position fields (0..255, or the
   999 unplaced sentinel -- 3 digits) and 256 rotation fields (1 digit), each
   preceded by ", ", plus the newline: 256*5 + 256*3 + 1 = 2049 bytes. The
   "<config>, <sol_idx>" prefix is written by the caller, which is the only place
   sol_idx is known. */
#define EMIT_LINE_MAX 3072

/* Completion files are block-buffered rather than line-buffered: a line is ~2 KB
   and line buffering spends one write() syscall per board. The trade is that a
   SIGKILL can now lose the tail of the buffer instead of nothing, so the file is
   flushed after every config, which bounds the loss to the config in flight. */
#define EMIT_FILE_BUF (1u << 20)

static void partial_outputs_flush(void) {
    for (int k = 0; k < PFILE_N; k++)
        if (g_partial_fp[k]) fflush(g_partial_fp[k]);
}

static void partial_outputs_close(void) {
    for (int k = 0; k < PFILE_N; k++) {
        if (g_partial_fp[k]) fclose(g_partial_fp[k]);
        g_partial_fp[k] = NULL;
    }
}

static void partial_outputs_open_base(const char *base) {
    static const char *const suffix[PFILE_N] = { "_partial", "_partial_B" };
    char path[1152];
    if (g_solid) {                  /* --solid: the partials join the solid batch */
        printf("[out] incomplete-top partials -> the solid search, written with the "
               "completions when they pass\n");
        return;
    }
    for (int k = 0; k < PFILE_N; k++) {
        if (k == PFILE_B && g_backtrack_row) continue;   /* one-break boards only */
        snprintf(path, sizeof path, "%s%s.csv", base, suffix[k]);
        g_partial_fp[k] = fopen(path, "a");
        if (!g_partial_fp[k]) fatal("cannot open %s: %s", path, strerror(errno));
        setvbuf(g_partial_fp[k], NULL, _IOFBF, EMIT_FILE_BUF);
        manifest_add(path);
    }
    if (top_partials())
        printf("[out] incomplete-top partials -> %s_partial.csv (stop-row boards whose top is "
               "filled only in part, append)\n", base);
    else if (g_backtrack_row)
        printf("[out] incomplete-top partials -> %s_partial.csv (one-break stop rows, "
               "append)\n", base);
    else
        printf("[out] incomplete-top partials -> %s_partial.csv (AB/AC/BC), "
               "%s_partial_B.csv (append)\n", base, base);
}

/* Decimal conversion. A board line is 512 of these and almost nothing else, so
   it is worth not going through fprintf's general machinery: measured ~2x on the
   exact emission pattern. */
static inline char *u32a(char *p, uint32_t v) {
    char t[10]; int k = 0;
    do { t[k++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (k) *p++ = t[--k];
    return p;
}

/* Does the board being formatted carry a piece at (r, c)? Rows below the top one
   are full; the top row carries only the columns in colmask. Anything above the
   top row is empty, which is what makes an attached row-13 clue isolated, and
   so is every band column under --backtrack_unlock_right. */
static inline bool cell_is_placed(int r, int c, int row, uint16_t colmask) {
    if (r < 0 || r > row || !((block_mask(r) >> c) & 1u)) return false;
    return (r < row) || ((colmask >> c) & 1u) != 0;
}

/* A stop-row board's extension above its top row (extend_board): n catalog
   orientations, the k-th on cell[k]. Under --random_edges the extension also
   chooses column 0 above the stop row: an index ci >= CATALOG_SIZE is then the
   frame-left edge g_edge_left[ci - CATALOG_SIZE]. */
#define EXT_MAX (EDGE_LEN * (EDGE_LEN + 1))
#define EXT_REG_MAX (EXT_MAX + PUZZLE_SIDE)     /* with the --cap_top cells on row 15 */
/* --cap_top: up to the TL corner and 14 top edges on row 15. */
typedef struct {
    uint8_t  n;
    uint8_t  cell[PUZZLE_SIDE], rot[PUZZLE_SIDE];
    uint16_t pid[PUZZLE_SIDE];
} Cap;
/* raw: layer_extend's result, which may reach any open cell, frame included:
   ci[k] is then a piece id and rot[k] its spin. */
typedef struct {
    uint16_t n;
    bool     raw;
    int16_t  brk;                         /* the cell of the extension's one break, -1 none */
    uint8_t  cell[NUM_PIECES];
    uint16_t ci[NUM_PIECES];
    uint8_t  rot[NUM_PIECES];
    Cap      cap;
} Ext;
static const Oriented *g_edge_left = NULL;    /* --random_edges: every edge, frame left */
static int             g_edge_left_n = 0;
static const Oriented *g_edge_up = NULL;      /* every edge, frame up (--cap_top) */
static uint8_t         g_up_by_in[NUM_COLORS_TOTAL][MAX_EDGE_TERMINALS];   /* by inner colour */
static uint8_t         g_up_by_in_n[NUM_COLORS_TOTAL];
static inline const Oriented *ext_or(uint16_t ci) {
    return ci < CATALOG_SIZE ? &g_cat[ci] : &g_edge_left[ci - CATALOG_SIZE];
}

/* Colour a piece at spin s shows on side d (0 top, 1 right, 2 bottom, 3 left). */
static inline int seed_side(uint32_t pid, uint32_t s, int d) {
    const int k = (int)((d + s) & 3u);
    return k == 0 ? g_seed_top[pid] : k == 1 ? g_seed_right[pid]
         : k == 2 ? g_seed_bottom[pid] : g_seed_left[pid];
}

/* Matched edges of a board given as per-piece position/rotation vectors: the
   junctions between two placed cells whose colours agree, out of 480. */
static int board_score(const uint32_t pos[NUM_PIECES], const uint32_t rot[NUM_PIECES]) {
    int16_t at[NUM_PIECES];
    for (int x = 0; x < NUM_PIECES; x++) at[x] = -1;
    for (int p = 0; p < NUM_PIECES; p++) if (pos[p] < NUM_PIECES) at[pos[p]] = (int16_t)p;
    int n = 0;
    for (int x = 0; x < NUM_PIECES; x++) {
        if (at[x] < 0) continue;
        const uint32_t p = (uint32_t)at[x];
        if (x % PUZZLE_SIDE < PUZZLE_SIDE - 1 && at[x + 1] >= 0) {
            const uint32_t q = (uint32_t)at[x + 1];
            n += seed_side(p, rot[p], 1) == seed_side(q, rot[q], 3);
        }
        if (x + PUZZLE_SIDE < NUM_PIECES && at[x + PUZZLE_SIDE] >= 0) {
            const uint32_t q = (uint32_t)at[x + PUZZLE_SIDE];
            n += seed_side(p, rot[p], 0) == seed_side(q, rot[q], 2);
        }
    }
    return n;
}

/* Flatten rows[0..row] into per-piece position/rotation vectors and write them
   as the 512 comma-separated fields that follow a line's prefix. colmask says
   which columns of the TOP row carry a piece (ROWMASK_FULL for a completed stop
   row, or AB/AC/BC/B for an --incomplete_top partial); every row below it is
   full either way. A mask rather than a last-placed column because the partial
   kinds leave a hole in the MIDDLE of the row, not only at its right end.
   board_arrays fills the per-piece vectors; format_board_tail writes them and
   returns the byte count. */
static void board_arrays(const RowChoice rows[EDGE_LEN], int row, uint16_t colmask,
                         int orient, const Ext *ext,
                         uint32_t pos[NUM_PIECES], uint32_t rot_arr[NUM_PIECES]) {
    for (int i = 0; i < NUM_PIECES; i++) { pos[i] = 999; rot_arr[i] = 0; }
    for (int r = 0; r <= row; r++) {
        uint16_t m = ((r == row) ? colmask : ROWMASK_FULL) & block_mask(r);
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!((m >> c) & 1u)) continue;
            uint16_t pid; uint8_t rot; board_cell(rows, r, c, &pid, &rot);
            pos[pid] = (uint32_t)(r * PUZZLE_SIDE + c); rot_arr[pid] = rot;
        }
    }
    bool ext_cell[NUM_PIECES] = { false };
    if (ext) {
        for (int k = 0; k < ext->n; k++) {
            if (ext->raw) {
                pos[ext->ci[k]] = ext->cell[k]; rot_arr[ext->ci[k]] = ext->rot[k];
            } else {
                const Oriented *o = ext_or(ext->ci[k]);
                pos[o->piece_id] = ext->cell[k]; rot_arr[o->piece_id] = o->rotation;
            }
            ext_cell[ext->cell[k]] = true;
        }
        for (int k = 0; k < ext->cap.n; k++) {          /* --cap_top, on row 15 */
            pos[ext->cap.pid[k]] = ext->cap.cell[k]; rot_arr[ext->cap.pid[k]] = ext->cap.rot[k];
        }
    }
    /* --clue_corners: also place the two row-13 clue pieces the beam never
       reaches, so every emitted board carries all the clues its orientation
       holds -- the viewer shows the corners pinned, and Stage C (and the end
       dives) must build around them. On a row-12 board each touches row 12
       with a junction the search did not choose; that edge may break, and it
       is scored like any other. Only a searched row 13 (--stop_row 13) fills
       their cells, and then they are left off. There is no choice of
       orientation here -- the board committed to one when it placed its row-2
       corners.

       Under --free_top_clue the extension treats those cells as ordinary ones
       and may have put the top-left clue anywhere above the stop row, or
       another piece on its cell. If it did not place it, the clue goes home
       only onto an empty cell whose placed neighbours it matches, so the board
       stays break-free; otherwise it is left for the dives. The top-right clue
       was held through the extension and is always left for the dives, which
       place it among the open cells -- the top-right corner the column-major
       extension leaves -- rather than on its own cell.

       Under --backtrack_unlock_right every corner clue whose cell is in the
       band goes home the same way, (2,13) included: the layered extension
       builds around it, and the search pins the stop-row cells under it. */
    if (orient >= 0 && (g_clue_mask & CLUE_CORNERS))
        for (int k = g_unlock_right ? 1 : CLUE_TOP_LEFT; k <= CLUE_TOP_RIGHT; k++) {
            const ClueCell *cc = &g_clue[orient][k];
            const int x = cc->row * PUZZLE_SIDE + cc->col;
            if (cell_is_placed(cc->row, cc->col, row, colmask)) continue;
            if (g_free_top_clue && k == CLUE_TOP_RIGHT) continue;   /* left for the dives */
            if (pos[cc->piece] != 999) continue;          /* the extension placed it */
            if (ext_cell[x]) continue;                     /* another piece holds the cell */
            if (g_free_top_clue) {
                const Oriented *o = &g_cat[g_clue_ci[orient][k]];
                bool fits = true;
                for (int d = 0; d < 4 && fits; d++) {
                    const int rr = cc->row + (d == 0) - (d == 2), cc2 = cc->col + (d == 1) - (d == 3);
                    const int y = rr * PUZZLE_SIDE + cc2;
                    int face = -1;                         /* the neighbour's facing colour */
                    if (cell_is_placed(rr, cc2, row, colmask) && cc2 > 0 && cc2 < PUZZLE_SIDE - 1) {
                        uint16_t pid; uint8_t rt; board_cell(rows, rr, cc2, &pid, &rt);
                        face = seed_side(pid, rt, (d + 2) & 3);
                    } else if (ext_cell[y]) {
                        for (int j = 0; j < ext->n; j++)
                            if (ext->cell[j] == y) { face = seed_side(ext_or(ext->ci[j])->piece_id,
                                                                     ext_or(ext->ci[j])->rotation, (d + 2) & 3); break; }
                    }
                    const int mine = d == 0 ? o->top : d == 1 ? o->right : d == 2 ? o->bottom : o->left;
                    if (face >= 0 && face != mine) fits = false;
                }
                if (!fits) continue;
            }
            pos[cc->piece]     = (uint32_t)x;
            rot_arr[cc->piece] = cc->spin;
        }
    /* Rotations mode: the rest of the fixed frame the search held -- the whole
       left column (cBL..cTL, one matched Euler trail) and the top-right corner.
       The config chose them before the first row and kept them out of the beam
       (beam_init_border puts all 17 in the used set), so no searched cell can
       hold them and none of them touches a searched cell with an edge the
       search did not score: above the top row their only placed neighbours are
       each other. Written only where the board is still empty, so rows the
       search placed are emitted exactly as before. Not under --random_edges,
       where the frame is a sample rather than an input, and not under
       --backtrack_unlock_right, whose band leaves that frame and the three
       corners free. */
    if (!g_random_edges && !g_unlock_right) {
        for (int r = 0; r < PUZZLE_SIDE; r++) {
            if (cell_is_placed(r, 0, row, colmask)) continue;
            const Oriented *o = g_cur_left->p[r];
            if (pos[o->piece_id] != 999)
                fatal("left-column piece %u (row %d) is already on the board",
                      o->piece_id, r);
            pos[o->piece_id]     = (uint32_t)(r * PUZZLE_SIDE);
            rot_arr[o->piece_id] = o->rotation;
        }
        const int tr = PUZZLE_SIDE * PUZZLE_SIDE - 1;
        if (!cell_is_placed(PUZZLE_SIDE - 1, PUZZLE_SIDE - 1, row, colmask)) {
            if (pos[g_cTR.piece_id] != 999)
                fatal("top-right corner %u is already on the board", g_cTR.piece_id);
            pos[g_cTR.piece_id]     = (uint32_t)tr;
            rot_arr[g_cTR.piece_id] = g_cTR.rotation;
        }
    }
}

static int format_board_tail(const RowChoice rows[EDGE_LEN], int row,
                             uint16_t colmask, int orient, const Ext *ext, char *out) {
    uint32_t pos[NUM_PIECES], rot_arr[NUM_PIECES];
    board_arrays(rows, row, colmask, orient, ext, pos, rot_arr);
    char *p = out;
    for (int i = 0; i < NUM_PIECES; i++) { *p++ = ','; *p++ = ' '; p = u32a(p, pos[i]); }
    for (int i = 0; i < NUM_PIECES; i++) { *p++ = ','; *p++ = ' '; p = u32a(p, rot_arr[i]); }
    *p++ = '\n';
    return (int)(p - out);
}

static int prepare_slot(const uint32_t pos[NUM_PIECES], const uint32_t rot[NUM_PIECES],
                        char *slot, uint16_t *score);

/* Emit one --incomplete_top partial: the parent's ancestry plus the stop-row
   segments named by colmask. Reconstruction, keys and formatting are parallel;
   only the dedup and the write are serialised. */
static void emit_incomplete(const BeamCtx *ctx, const BeamEntry *parent,
                            const RowChoice *mv, int row, uint16_t colmask) {
    PartialKind kind = partial_kind_from_mask(colmask);
    FILE **fp = &g_partial_fp[partial_file_of(kind)];
    if (!*fp && !g_solid) return;

    RowChoice rows[EDGE_LEN];
    rows[row] = *mv;
    collect_rows(ctx, parent, rows);

    const int orient = ENTRY_HAS_ORIENT(parent) ? (int)ENTRY_ORIENT(parent) : -1;
    uint16_t seq[PUZZLE_SIDE];
    int n = 0;
    for (int c = 1; c < PUZZLE_SIDE; c++) {
        if (!((colmask >> c) & 1u)) continue;
        uint8_t rot;
        board_cell(rows, row, c, &seq[n++], &rot);
    }
    uint64_t keys[PUZZLE_SIDE];
    partial_keys(parent->used, kind, orient, seq, n, keys);

    char line[EMIT_LINE_MAX];
    int len;
    if (g_solid) {                  /* --solid: into the configuration's solid batch */
        uint32_t pos[NUM_PIECES], rot[NUM_PIECES];
        uint16_t sc;
        board_arrays(rows, row, colmask, orient, NULL, pos, rot);
        len = prepare_slot(pos, rot, line, &sc);
    } else
        len = format_board_tail(rows, row, colmask, orient, NULL, line);

    #pragma omp critical(e555_incomplete)
    {
        if ((*fp || g_solid) && partial_dedup_accept(keys, n) && !partial_cap_drop()) {
            g_part_total[kind]++;
            g_part_count[kind]++;
            g_partial_count++;
            uint64_t sol_idx = g_partial_total++;
            if (g_solid) {
                if (solid_room()) {
                    uint16_t pid[NUM_PIECES];
                    memcpy(pid, line, sizeof pid);
                    dv_add(pid, (const uint8_t *)line + sizeof pid);
                    g_solid_queued++;
                }
            } else {
                fprintf(*fp, "%s, %" PRIu64, g_board_id_str, sol_idx);
                fwrite(line, 1, (size_t)len, *fp);
            }
        }
    }
}

/* BeamEntry.color_consumed is indexed by INNER_IDX and commit_row writes all four
   faces of every placed inner piece without a color_is_inner guard -- the guard
   would cost four branches per piece in the hottest loop in the program. That is
   sound only because an inner piece carries inner colors on every face: the seed
   loader keeps a piece as inner exactly when it has no frame side, and the
   canonical seed's 196 inner pieces have all 784 faces in COLOR_MIN..COLOR_MAX.
   It is a property of the seed file, not of the code, so check it once here
   rather than trusting it. */
static void init_check_inner_faces(void) {
    for (int i = 0; i < g_cat_count; i++) {
        const Oriented *o = &g_cat[i];
        int f[4] = { o->top, o->right, o->bottom, o->left };
        for (int k = 0; k < 4; k++)
            if (!color_is_inner(f[k]))
                fatal("inner piece %u presents non-inner color %d; the beam's "
                      "color counters are indexed over inner colors only",
                      o->piece_id, f[k]);
    }
}

/* -- Mahalanobis scoring (full finite-population covariance) ----------------- */
/* Measures how atypical the placed pieces' inner-color consumption vector is,
 * relative to drawing the same number of pieces uniformly without replacement
 * (hypergeometric): d2n = D^2 / E[D^2], where D^2 is the Mahalanobis distance in
 * the 16-dim Helmert contrast space of the 17 inner-color counts. d2n has
 * expectation 1 for a typical random sample; with lambda > 0 the score REWARDS
 * atypical usage (empirically, exhausting some colors early helps the endgame). */
#define MAHA_DIM 16

static double g_maha_W[MAHA_DIM][NUM_INNER_COLORS];
static double g_maha_Wtotal[MAHA_DIM];
static int    g_maha_M;

static void build_maha_tables(void) {
    int M = g_num_inner, NC = NUM_INNER_COLORS, DM = MAHA_DIM;
    g_maha_M = M;
    static double f[EXPECTED_INNER][NUM_INNER_COLORS];
    memset(f, 0, sizeof f);
    for (int ii = 0; ii < M; ii++) {
        int pid = g_inner_ids[ii];
        int e[4] = { g_seed_top[pid], g_seed_right[pid], g_seed_bottom[pid], g_seed_left[pid] };
        for (int k = 0; k < 4; k++) if (color_is_inner(e[k])) f[ii][INNER_IDX(e[k])] += 1.0;
    }
    double total[NUM_INNER_COLORS] = {0};
    static double cross[NUM_INNER_COLORS][NUM_INNER_COLORS];
    memset(cross, 0, sizeof cross);
    for (int ii = 0; ii < M; ii++)
        for (int ci = 0; ci < NC; ci++) {
            total[ci] += f[ii][ci];
            for (int di = 0; di < NC; di++) cross[ci][di] += f[ii][ci]*f[ii][di];
        }
    static double A[NUM_INNER_COLORS][NUM_INNER_COLORS];
    for (int ci = 0; ci < NC; ci++) for (int di = 0; di < NC; di++)
        A[ci][di] = (double)M*cross[ci][di] - total[ci]*total[di];
    double B[MAHA_DIM][NUM_INNER_COLORS]; memset(B, 0, sizeof B);
    for (int k = 0; k < DM; k++) {
        double s = 1.0 / sqrt((double)(k+1)*(double)(k+2));
        for (int j = 0; j <= k; j++) B[k][j] = s;
        B[k][k+1] = -(double)(k+1)*s;
    }
    static double BA[MAHA_DIM][NUM_INNER_COLORS]; memset(BA, 0, sizeof BA);
    for (int k = 0; k < DM; k++) for (int ci = 0; ci < NC; ci++) for (int di = 0; di < NC; di++)
        BA[k][di] += B[k][ci]*A[ci][di];
    double G0[MAHA_DIM][MAHA_DIM]; memset(G0, 0, sizeof G0);
    for (int k1 = 0; k1 < DM; k1++) for (int k2 = 0; k2 < DM; k2++) for (int di = 0; di < NC; di++)
        G0[k1][k2] += BA[k1][di]*B[k2][di];
    double L[MAHA_DIM][MAHA_DIM]; memcpy(L, G0, sizeof L);
    for (int i = 0; i < DM; i++)
        for (int j = 0; j <= i; j++) {
            double s = L[i][j];
            for (int kk = 0; kk < j; kk++) s -= L[i][kk]*L[j][kk];
            if (i == j) { if (s < 1e-12) fatal("maha: covariance not positive-definite at pivot %d", i); L[i][j] = sqrt(s); }
            else { L[i][j] = s / L[j][j]; L[j][i] = 0.0; }
        }
    for (int c = 0; c < NC; c++) {
        double w[MAHA_DIM];
        for (int k = 0; k < DM; k++) { double s = B[k][c]; for (int j = 0; j < k; j++) s -= L[k][j]*w[j]; w[k] = s/L[k][k]; }
        for (int k = 0; k < DM; k++) g_maha_W[k][c] = w[k];
    }
    for (int k = 0; k < DM; k++) { double s = 0.0; for (int ci = 0; ci < NC; ci++) s += g_maha_W[k][ci]*total[ci]; g_maha_Wtotal[k] = s; }
}

/* The RAW statistic: d2n, with no weight and no row schedule.
 *
 * The schedule this replaced returned 0 outside rows 3..9 and peaked at row 6.
 * That was the wrong shape twice over. Selection only binds where the deduped
 * pool exceeds the row width -- measured at rows 4..7, since select_beam returns
 * every candidate untouched when kept <= K -- so the row-3 and row-8/9 tails
 * were weightless anyway, and killing the term at rows 10+ removed nothing that
 * was acting. What the term actually needed was not a schedule but a common
 * SCALE: d2n's spread varies by row (measured ~0.44 to ~0.73), so a fixed
 * coefficient means a different effective weight at every depth. color_term
 * divides that spread out instead. */
static inline double maha_d2n(const BeamEntry *t, int row) {
    int n = EDGE_LEN * row, M = g_maha_M;
    double fn = (double)n*(double)(M-n) / ((double)M*(double)M*(double)(M-1));
    if (fn <= 0.0) return 0.0;
    double n_over_M = (double)n/(double)M, d2 = 0.0;
    for (int k = 0; k < MAHA_DIM; k++) {
        double wx = -n_over_M*g_maha_Wtotal[k];
        for (int ci = 0; ci < NUM_INNER_COLORS; ci++) wx += g_maha_W[k][ci]*(double)t->color_consumed[ci];
        d2 += wx*wx;
    }
    return d2 / (fn*16.0);
}

/* Live per-row normalisation of d2n.
 *
 * The hybrid wants the Mahalanobis correction to carry a FIXED spread in score
 * units at every depth -- lambda_Mahalanobis is read as a score standard
 * deviation, not as a raw coefficient. That needs sigma_r, which is measured
 * rather than tabulated: every scored candidate feeds a padded per-thread
 * accumulator, and expand_row reduces them at the end of the row. Scoring row r
 * therefore uses row r-1's spread.
 *
 * Measuring beats freezing a table here. A frozen table is a calibration tied to
 * the seed, the borders and the beam shape, and it goes stale silently when any
 * of them move -- which they will, since the generation changes in this same
 * commit are meant to move exactly the rows this is measured over. The cost is
 * that r-1's sigma is an approximation to r's: adjacent rows differ by ~5-6% in
 * the reference table, well inside the useful band for lambda. Rows with no
 * usable measurement return 0, so the term simply stands down. */
#define MAX_ACC_THREADS 256
#define ACC_STRIDE      8               /* one cache line per thread, no sharing */
#define MAHA_MIN_SAMPLES 64.0           /* below this a spread is mostly noise */

static double g_d2n_acc[MAX_ACC_THREADS][ACC_STRIDE];   /* [0]=sum [1]=sumsq [2]=n */
/* The current configuration's estimate of a row drives the next row. Where a
   row is too thin to measure, scoring falls back to the run-pooled estimate of
   that row rather than to whichever earlier configuration happened to run
   last: a configuration is its own regime (its border fixes the colour supply),
   and a stale spread from another one scales the correction wrongly. */
static double g_maha_local_mean[EDGE_LEN + 2];
static double g_maha_local_sd[EDGE_LEN + 2];
static double g_maha_local_n[EDGE_LEN + 2];
static double g_maha_pool_sum[EDGE_LEN + 2];
static double g_maha_pool_sumsq[EDGE_LEN + 2];
static double g_maha_pool_n[EDGE_LEN + 2];

static inline void maha_acc(double d2n) {
    int th = omp_get_thread_num();
    if (th >= MAX_ACC_THREADS) return;          /* absurd --threads: stand down */
    g_d2n_acc[th][0] += d2n;
    g_d2n_acc[th][1] += d2n * d2n;
    g_d2n_acc[th][2] += 1.0;
}

/* A new configuration starts without a local estimate of any row. */
static void maha_reset_config(void) {
    memset(g_maha_local_mean, 0, sizeof g_maha_local_mean);
    memset(g_maha_local_sd,   0, sizeof g_maha_local_sd);
    memset(g_maha_local_n,    0, sizeof g_maha_local_n);
}

/* Reduce the row's accumulators and reset them. Summed in a FIXED thread order,
   so the result does not depend on how the row's work happened to be scheduled;
   it still depends on the thread COUNT, as every other float sum here does. The
   row's samples always join the run pool; the configuration's own estimate is
   replaced only when the row had enough of them. */
static void maha_close_row(int row) {
    double sum = 0.0, sumsq = 0.0, n = 0.0;
    for (int th = 0; th < MAX_ACC_THREADS; th++) {
        sum += g_d2n_acc[th][0]; sumsq += g_d2n_acc[th][1]; n += g_d2n_acc[th][2];
        g_d2n_acc[th][0] = g_d2n_acc[th][1] = g_d2n_acc[th][2] = 0.0;
    }
    if (row < 0 || row > EDGE_LEN + 1 || n <= 0.0) return;

    g_maha_pool_sum[row]   += sum;
    g_maha_pool_sumsq[row] += sumsq;
    g_maha_pool_n[row]     += n;

    if (n < MAHA_MIN_SAMPLES) return;
    double mean = sum / n;
    double var  = sumsq / n - mean * mean;
    g_maha_local_mean[row] = mean;
    g_maha_local_sd[row]   = (var > 1e-18) ? sqrt(var) : 0.0;
    g_maha_local_n[row]    = n;
}

static bool maha_calibration(int source_row, double *mean, double *sd) {
    if (source_row < 0 || source_row > EDGE_LEN + 1) return false;
    if (g_maha_local_n[source_row] >= MAHA_MIN_SAMPLES
        && g_maha_local_sd[source_row] > 0.0) {
        *mean = g_maha_local_mean[source_row];
        *sd   = g_maha_local_sd[source_row];
        return true;
    }
    double n = g_maha_pool_n[source_row];
    if (n < MAHA_MIN_SAMPLES) return false;
    double m = g_maha_pool_sum[source_row] / n;
    double v = g_maha_pool_sumsq[source_row] / n - m * m;
    if (!(v > 1e-18)) return false;
    *mean = m;
    *sd = sqrt(v);
    return true;
}

/* -- The closure objective: exact pairing combinatorics (--lambda_J) --------- */
/* Every free inner half-edge must eventually meet another of the SAME color. Of
 * the (2A-1)!! ways to pair up 2A = sum_c S_c free half-edges, prod_c (S_c-1)!!
 * are color-consistent, so
 *
 *     P = prod_c (S_c-1)!! / (2A-1)!!
 *
 * which is zero exactly when some S_c is odd -- parity_ok's evenness test and
 * this objective are one formula, hard part and soft part. Stirling turns its
 * log into -A*H(pi), i.e. (up to a constant at fixed depth)
 *
 *     J_conc = A_tot * KL(pi || uniform),   pi_c = S_c / sum_d S_d
 *
 * "how far this board's remaining color mix has drifted from flat, weighted by
 * how many pairings are left to make". It is convex, so it rewards EXTREME
 * profiles -- exhausting some colors -- without ever naming which: at a balanced
 * start it is identically zero and has no preference to express. J_dem is the
 * companion term for demands already committed (frontier tops, side interfaces,
 * top border): each must find a half-edge of its color in the residual supply R,
 * which is a safety rail against burning a color the frontier still needs.
 *
 * Both are written centred (S_c/Sbar, R_c/Rbar). Both sums are constant across
 * siblings at a given row, so centring cannot change the ranking; it keeps the
 * value near 0 instead of near 1600 nats, so any swept weight keeps its
 * meaning when the weights are swept.
 *
 * Unlike maha_d2n this reads S and R off the board, so it needs no assumption
 * that n = 14*row matches the real piece count -- it is exact from a partial. */
#define LOGTAB_N 801                    /* > 784 = every inner half-edge */
static double g_logtab[LOGTAB_N];

static void build_logtab(void) {
    g_logtab[0] = 0.0;                  /* the x*log(x) -> 0 limit at x = 0 */
    for (int i = 1; i < LOGTAB_N; i++) g_logtab[i] = log((double)i);
}

static inline double closure_raw(const BeamEntry *t) {
    int S[NUM_INNER_COLORS], R[NUM_INNER_COLORS], D[NUM_INNER_COLORS];
    int sumS = 0, sumR = 0;
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
        int c = COLOR_MIN + ci;
        R[ci] = g_inner_color_total[c] - t->color_consumed[INNER_IDX(c)];
        D[ci] = t->req_exposed[INNER_IDX(c)];
        S[ci] = R[ci] - D[ci];
        sumR += R[ci]; sumS += S[ci];
    }
    const double logSbar = (sumS > 0) ? log((double)sumS / NUM_INNER_COLORS) : 0.0;
    const double logRbar = (sumR > 0) ? log((double)sumR / NUM_INNER_COLORS) : 0.0;
    double conc = 0.0, dem = 0.0;
    for (int ci = 0; ci < NUM_INNER_COLORS; ci++) {
        if (S[ci] > 0) conc += (double)S[ci] * (g_logtab[S[ci]] - logSbar);
        /* The marked colours of --exhaust_inner_color are meant to run low
           while the frontier still shows them: no penalty for that. */
        if (D[ci] > 0 && !(g_exin_dem_skip >> ci & 1u)) dem += (double)D[ci] * (g_logtab[R[ci]] - logRbar);
    }
    return 0.5 * conc + dem;
}

/* Does the Mahalanobis correction score the candidates of `row`? Not when they
 * are the backtracker's roots, chosen by --backtrack_row_factor M > 0, unless
 * --root_with_Maha. The term buys room late in the beam at the price of room in
 * the next rows: a beam row pays that for the rows it still has to choose, but
 * above the roots every row is searched exhaustively, and the next rows' room is
 * what the search turns into boards. Measured on the route of 3.1 (stop row 11,
 * backtrack row 6, 4 threads, 156-174 paired configurations): ranking the roots
 * with --lambda_J 1 --lambda_Mahalanobis -0.25 instead of the beam's weights
 * found more stop-row boards on 121 of 156 configurations under J1 M1 and on 147
 * of 174 under J3 M2 (+16% and +22% at row 11, best dive better 40:22 and
 * 49:24, 7% more time each). Offline, on children labelled by exhaustive
 * search, 0 kept about three quarters of that gain; 0 is what this applies,
 * with the row's own J. Row N then takes no d2n samples: no beam row reads them. */
static inline bool maha_scores(int row) {
    return g_lambda_maha != 0.0
        && (g_root_maha || !g_backtrack_row || g_bt_factor == 0 || (uint32_t)row != g_backtrack_row);
}

/* The colour part of the score: closure, plus a small piece-structure correction.
 *
 *     lambda_J * C(t)  +  lambda_Mahalanobis * (d2n - mu_r) / sigma_r
 *
 * Closure is the primary objective -- it is demand-aware, it is a log
 * probability so it adds to the fan-out log count in the same units, and a
 * sweep put it 2.64x ahead of no colour term on 20 of 20 paired configs.
 * Mahalanobis is the correction, not a co-equal term: the two correlate ~0.88,
 * so most of what it adds repeats closure, and the genuinely new signal -- the
 * part that knows half-edges arrive four at a time on indivisible pieces --
 * has a spread of only ~0.29 nats at the recommended weight.
 *
 * Both terms are always live (but for the roots' ranking, maha_scores). A
 * model is chosen by zeroing a weight, which is why there is no --score_model
 * any more: --lambda_Mahalanobis 0 is closure alone, --lambda_J 0 is
 * Mahalanobis alone.
 *
 * The d2n sample is taken for EVERY scored candidate, whether or not the
 * correction can be normalised yet -- that is what gives the next row its
 * sigma. It is also taken before the --bc_window best child is chosen, so the
 * population measured is the population the score ranks.
 *
 * (--avail_correct used to be added here. It is gone: it lost 61 of 61 paired
 * configs, and cost 32% against closure and 13% against the hybrid. It rewards
 * holding abundant frontier colours, while closure often wants to spend a
 * colour whose demand is already covered -- they pull against each other.) */
static inline double color_term(const BeamEntry *t, int row) {
    double s = g_lambda_J * closure_raw(t);
    if (maha_scores(row)) {
        double d2n = maha_d2n(t, row);
        maha_acc(d2n);
        double mean = 0.0, sd = 0.0;
        if (row >= 2 && maha_calibration(row - 1, &mean, &sd))
            s += g_lambda_maha * (d2n - mean) / sd;
    }
    return s;
}


/* -- Scoring (one-row lookahead + heuristic terms) --------------------------- */

/* The child's exposed tops key the next row. Segment A's next cell uses the
   FIXED next left-column color (exact); B and C use the left-agnostic fan-out
   table (their next left neighbour is unknown until A/B are chosen). Any
   NULL/zero is an exact one-row death -> the child is rejected. Applied on beam
   rows only: stop-row boards are emitted without this gate (see try_A). */
/* -- Clue plumbing ---------------------------------------------------------- */

static bool g_clue_debug  = false;   /* E555_CLUE_DEBUG=1 */
/* --pin_clue N: 0 = off (hedge over all four frames, the default), 1..4 = pin
   the frame whose center clue sits in that quadrant. Kept as the raw N rather
   than the resolved orientation so the [cmd] line can echo back what was typed. */
static int  g_pin_clue    = 0;
static uint64_t g_dbg_nA[EDGE_LEN+2], g_dbg_nB[EDGE_LEN+2], g_dbg_nC[EDGE_LEN+2], g_dbg_calls[EDGE_LEN+2];
static int  g_clue_first[4];         /* lowest row that owes a pin, per orientation */
static int  g_clue_last_assign = -1; /* last row at which a board may still commit */

static uint16_t cat_index_of(uint16_t pid, uint8_t spin) {
    for (int i = 0; i < g_cat_count; i++)
        if (g_cat[i].piece_id == pid && g_cat[i].rotation == spin) return (uint16_t)i;
    fatal("clue piece %u spin %u is not in the oriented catalog", pid, spin);
    return 0;
}

/* Is this clue entry active under the current flags? Entry 0 is the center. */
static inline bool clue_on(int k) {
    return (k == 0) ? (g_clue_mask & CLUE_CENTER) != 0 : (g_clue_mask & CLUE_CORNERS) != 0;
}

static void init_clue_tables(void) {
    if (!g_clue_mask) return;
    g_clue_debug = getenv("E555_CLUE_DEBUG") != NULL;
    for (int o = 0; o < 4; o++) {
        for (int k = 0; k < CLUE_N; k++)
            g_clue_ci[o][k] = cat_index_of(g_clue[o][k].piece, g_clue[o][k].spin);
        /* The table's shape is load-bearing everywhere below; assert it once. */
        if (g_clue[o][1].row != 2 || g_clue[o][1].col != 2 ||
            g_clue[o][2].row != 2 || g_clue[o][2].col != 13)
            fatal("clue table: entries 1,2 must be the row-2 corners");
        if (g_clue[o][3].row != 13 || g_clue[o][4].row != 13)
            fatal("clue table: entries 3,4 must sit on row 13");
        /* The lookahead's dead-start test counts reserved clue pieces as used
           when it fills column 1 (dead_start_checked). */
        for (int k = 0; k < CLUE_N; k++)
            if (g_clue[o][k].col == 1) fatal("clue table: entry %d sits in column 1", k);
        /* The first row at which o demands anything is the PUSH-DOWN row, one
           below its lowest clue -- that is where a board commits, not the clue's
           own row. Corners put it at row 1, the center at 6 or 7. */
        g_clue_first[o] = 99;
        for (int k = 0; k < CLUE_N_REACHABLE; k++) {     /* row 13 pins nothing */
            if (!clue_on(k)) continue;
            int r = g_clue[o][k].row - 1;
            if (r < 1) r = 1;
            if (r < g_clue_first[o]) g_clue_first[o] = r;
        }
    }
    for (int o = 0; o < 4; o++)
        if ((g_clue_orients & (1u << o)) && g_clue_first[o] < 99 &&
            g_clue_first[o] > g_clue_last_assign) g_clue_last_assign = g_clue_first[o];
}

/* Pins owed by `row` under orientation o: pin_idx[s] is the position within
   segment s (0=A,1=B,2=C) that is nailed down, or -1. Returns true if o owes
   anything, in which case the row must go through expand_clued.

   Two rules, and the second is the one that is easy to miss: a clue ON this row
   fixes a piece, and a clue on the row ABOVE fixes a COLOR here, because a
   clue's bottom face has to meet whatever sits under it. Demanding that color
   while the segments are being generated is what keeps the row alive; filtering
   finished children instead is not equivalent in effect, because the beam keeps
   about one child per A record, so rejecting the ~94% that miss starves the row
   rather than reshaping it. Measured on the row-2 corners: 22 surviving boards
   filtering against 3328 pinning.

   Driving both rules off the table rather than hard-coding the row-1 case makes
   them cover every clue the search actually places: the row-2 corners and the
   center's row 6-or-7 push-down, which is what the beam pays for most (without
   it the center row kept 1075 boards of 104833).

   Entries 3..4 pin NOTHING. They sit on row 13, which no legal --stop_row
   reaches, so they are only ever reserved -- and a clue that is never placed has
   no business constraining the row below it. Pinning row 12 under them bought a
   matching junction for two optional pieces and cost the whole row: a pinned row
   goes through expand_clued, which skips the --incomplete_top emitters, so every
   11-of-16 board at the hardest row in the search was silently thrown away. Rows
   11 and 12 are where the search nearly dies; nothing there is worth spending on
   a clue this program does not enforce.

   Only one pin per segment is representable. Within a single orientation no row
   ever wants two -- row 2 puts its pair in segments A and C, the center is alone
   in B -- and init asserts the table shape that guarantees it. */
static bool clue_pins_for(int row, int o, int pin_idx[3], int pin_kind[3],
                          uint16_t pin_val[3]) {
    pin_idx[0] = pin_idx[1] = pin_idx[2] = -1;
    pin_kind[0] = pin_kind[1] = pin_kind[2] = PIN_PIECE;
    pin_val[0] = pin_val[1] = pin_val[2] = 0;

    bool any = false;
    for (int k = 0; k < CLUE_N; k++) {
        if (!clue_on(k)) continue;
        const ClueCell *cc = &g_clue[o][k];
        int c = -1, kind = PIN_PIECE; uint16_t val = 0;
        if (k >= CLUE_N_REACHABLE) continue;              /* row 13: never searched */
        if (cc->row == row) {                            /* the clue itself */
            c = cc->col; kind = PIN_PIECE; val = g_clue_ci[o][k];
        } else if (cc->row == row + 1) {                 /* the color it will sit on */
            c = cc->col; kind = PIN_TOPCOLOR; val = g_cat[g_clue_ci[o][k]].bottom;
        }
        if (c < 1 || c > EDGE_LEN) continue;             /* cols 1..14 are the segments */
        int s = (c - 1) / CHAIN_LEN;
        if (pin_idx[s] >= 0) fatal("clue table: row %d wants two pins in segment %d", row, s);
        pin_idx[s] = (c - 1) % CHAIN_LEN; pin_kind[s] = kind; pin_val[s] = val;
        any = true;
    }
    return any;
}

/* E555_CLUE_DEBUG=1: the whole pin schedule, once, before any search runs.
   Rows 11 and 12 are reached so rarely that a live run is a poor way to check
   what they owe, and the schedule is entirely determined by the table -- so
   print it instead of hunting for a board that gets there. */
static void clue_dump_schedule(void) {
    if (!g_clue_mask || !g_clue_debug) return;
    for (int o = 0; o < 4; o++) {
        if (!(g_clue_orients & (1u << o))) continue;
        printf("[clue] orientation %d commits at row %d\n", o, g_clue_first[o]);
        for (int r = 1; r <= EDGE_LEN; r++) {
            int pi[3], pk[3]; uint16_t pv[3];
            if (!clue_pins_for(r, o, pi, pk, pv)) continue;
            printf("[clue]   row %2d:", r);
            for (int s = 0; s < 3; s++) {
                if (pi[s] < 0) continue;
                if (pk[s] == PIN_PIECE)
                    printf("  seg%c[%d] = piece %u", 'A' + s, pi[s], g_cat[pv[s]].piece_id);
                else
                    printf("  seg%c[%d] = color %u below a clue", 'A' + s, pi[s], pv[s]);
            }
            printf("\n");
        }
    }
    fflush(stdout);
}

/* -- Rotations-row echo ------------------------------------------------------ */

/* Rotations row `want`, verbatim, and the comment line nearest above it (the
   Stage A "#  TOP=.. RIGHT=.. BOTTOM=.. LEFT=..  Score=.." line), so the log
   carries the border it was run on: if the rotations file is lost, the row can
   be rebuilt from the log. Nothing is recomputed -- the trail counts and score
   are echoed as the file states them.

   Rows are counted exactly as read_one_border_row counts them: a line whose
   first non-blank character is '#' or '%' is a comment, a blank line is
   skipped, anything else is a data row. The comment is the last comment line
   after the previous data row, or NULL when there is none. Both strings are
   malloc'd without the line ending; the caller frees them. */
static bool read_border_row_text(const char *path, uint32_t want,
                                 char **row_out, char **comment_out)
{
    *row_out = NULL; *comment_out = NULL;
    FILE *f = fopen(path, "r");
    if (!f) fatal("cannot open rotation CSV %s: %s", path, strerror(errno));
    char *line = NULL, *comment = NULL; size_t sz = 0; ssize_t len;
    uint32_t data_idx = 0; bool found = false;
    while ((len = getline(&line, &sz, f)) >= 0) {
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        const char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '\0') continue;
        if (*s == '#' || *s == '%') { free(comment); comment = strdup(line); continue; }
        if (data_idx++ == want) {
            *row_out = strdup(line); *comment_out = comment; comment = NULL;
            found = true; break;
        }
        free(comment); comment = NULL;
    }
    free(comment); free(line); fclose(f);
    return found;
}

/* ===========================================================================
 * Top-corner supply  (--lambda_corners)
 * ===========================================================================
 * The model, the exact block catalogs, the alive counting and the stop-row
 * report are the shared tc_* code in E555_database.c/.h (see the header for
 * the templates and the step score). The beamer keeps what is its own: the
 * flag and the per-configuration calibration of u_row.
 *
 * u_row is the standard deviation of the rest of the score, so lambda is in
 * score-SD units like --lambda_Mahalanobis. Here it is taken from this
 * configuration's previous row first, then that row pooled over the run, then
 * this row pooled over earlier configurations, else one nat.
 * =========================================================================== */

static double g_lambda_corners = 0.0;   /* --lambda_corners [X]; 0 = off */
static bool   g_corners_on     = false;
static double g_corner_u = 1.0;          /* u_row for the row being expanded */

/* --lambda_reserve F: keep the double-decker TOP reserve for last. Stage A
   --double_decker marks the pieces it reserves for row 14 in the rotations row
   (spin 1 = TOP, 2 = BOTTOM, 3 = LEFT or RIGHT); every TOP piece a board has placed costs F
   score-SDs, in the same u_row unit as --lambda_corners, so the two terms add
   and either can run alone. Nothing is held: a board may still spend a reserve
   piece when nothing else fits, and the dives treat the reserve as free. The
   mask is filled per border row by reserve_row, also with F = 0, so the
   stop-row report can say how much of the reserve an unpenalised run spends. */
static double   g_lambda_reserve = 0.0;
static bool     g_aux_on = false;       /* either term on: u_row is measured */
static uint64_t g_top_mask[4];          /* this border row's TOP reserve */
static int      g_top_n = 0;
static uint64_t g_rsv_boards = 0, g_rsv_free_sum = 0, g_rsv_marked_sum = 0;

/* TOP reserve pieces a board has NOT placed yet. */
static inline int top_free(const uint64_t used[4]) {
    int n = 0;
    for (int k = 0; k < 4; k++) n += __builtin_popcountll(used[k] & g_top_mask[k]);
    return g_top_n - n;
}

/* The TOP reserve of one border row: the inner pieces with spin 1, read only
   when the Stage A comment's `Decker=a/b/c/d` (TOP/RIGHT/BOTTOM/LEFT, `-` for
   a classic side) shows TOP two tall. Another two-tall side marks its pieces
   2 (BOTTOM) or 3 (LEFT/RIGHT); an older row marked every side with 1, so a
   row with another two-tall side but no piece coded 2 or 3 cannot be split,
   and gets no mask, with a note. */
static void reserve_row(uint32_t row, const char *comment, const uint8_t spins[NUM_PIECES]) {
    memset(g_top_mask, 0, sizeof g_top_mask);
    g_top_n = 0;
    const char *d = NULL;
    for (const char *q = comment ? strstr(comment, "Decker=") : NULL; q; q = strstr(q + 1, "Decker="))
        if (q == comment || q[-1] == ' ' || q[-1] == '\t' || q[-1] == '#') { d = q + 7; break; }
    if (!d) return;
    bool two[4] = { false, false, false, false };
    int n = 0;
    for (; n < 4 && *d && *d != ' ' && *d != '\t' && *d != '\n' && *d != '\r'; n++) {
        two[n] = *d != '-';
        while (*d && *d != '/' && *d != ' ' && *d != '\t' && *d != '\n' && *d != '\r') d++;
        if (*d == '/') d++;
    }
    if (n != 4 || !two[0]) return;
    bool coded = false, marked = false;
    for (int i = 0; i < EXPECTED_INNER; i++) {
        coded |= spins[g_inner_ids[i]] >= 2;
        marked |= spins[g_inner_ids[i]] != 0;
    }
    if (!marked) return;                 /* counted over the whole pool: no reserve */
    if ((two[1] || two[2] || two[3]) && !coded) {
        printf("[reserve] border row %u: marks from an older --double_decker with another "
               "two-tall side -- the TOP reserve cannot be told apart, so it is not tracked\n", row);
        return;
    }
    for (int i = 0; i < EXPECTED_INNER; i++) {
        const int pid = g_inner_ids[i];
        if (spins[pid] != 1) continue;
        used_set(g_top_mask, (uint16_t)pid);
        g_top_n++;
    }
    printf("[reserve] border row %u: %d TOP reserve piece(s)%s\n", row, g_top_n,
           g_lambda_reserve > 0.0 ? ", each placed one costs --lambda_reserve" : ", tracked only");
    fflush(stdout);
}

static inline void rsv_tally(int free_n) {
    if (!g_top_n) return;
    g_rsv_boards++; g_rsv_free_sum += (uint64_t)free_n; g_rsv_marked_sum += (uint64_t)g_top_n;
}

static double g_cu_acc[MAX_ACC_THREADS][ACC_STRIDE];
static double g_cu_local_sd[EDGE_LEN + 2], g_cu_local_n[EDGE_LEN + 2];
static double g_cu_pool_sum[EDGE_LEN + 2], g_cu_pool_sumsq[EDGE_LEN + 2],
              g_cu_pool_n[EDGE_LEN + 2];

static void corner_reset_config(void)
{
    memset(g_cu_local_sd, 0, sizeof g_cu_local_sd);
    memset(g_cu_local_n,  0, sizeof g_cu_local_n);
}

static void corner_close_row(int row)
{
    if (!g_aux_on) return;
    double sum = 0.0, sumsq = 0.0, n = 0.0;
    for (int th = 0; th < MAX_ACC_THREADS; th++) {
        sum += g_cu_acc[th][0]; sumsq += g_cu_acc[th][1]; n += g_cu_acc[th][2];
        g_cu_acc[th][0] = g_cu_acc[th][1] = g_cu_acc[th][2] = 0.0;
    }
    if (row < 0 || row > EDGE_LEN + 1 || n <= 0.0) return;
    g_cu_pool_sum[row] += sum; g_cu_pool_sumsq[row] += sumsq; g_cu_pool_n[row] += n;
    if (n < MAHA_MIN_SAMPLES) return;
    double m = sum / n, v = sumsq / n - m * m;
    g_cu_local_sd[row] = (v > 1e-18) ? sqrt(v) : 0.0;
    g_cu_local_n[row]  = n;
}

static double corner_pooled_sd(int row)
{
    if (row < 0 || row > EDGE_LEN + 1) return 0.0;
    double n = g_cu_pool_n[row];
    if (n < MAHA_MIN_SAMPLES) return 0.0;
    double m = g_cu_pool_sum[row] / n, v = g_cu_pool_sumsq[row] / n - m * m;
    return (v > 1e-18) ? sqrt(v) : 0.0;
}

static double corner_unit(int row)
{
    int src = row - 1;
    if (src >= 0 && g_cu_local_n[src] >= MAHA_MIN_SAMPLES && g_cu_local_sd[src] > 0.0)
        return g_cu_local_sd[src];
    double sd = corner_pooled_sd(src);
    if (sd > 0.0) return sd;
    sd = corner_pooled_sd(row);
    return sd > 0.0 ? sd : 1.0;
}

/* The corner and reserve terms. `pre` is the rest of the child's score, which
   is what u_row measures the spread of -- sampled once here, before either
   term, so each keeps the unit it would have alone. The board's clue frame
   picks the corner catalog. */
static inline double aux_term(const BeamEntry *t, int row, bool at_stop, double pre)
{
    int th = omp_get_thread_num();
    if (th >= 0 && th < MAX_ACC_THREADS) {
        g_cu_acc[th][0] += pre; g_cu_acc[th][1] += pre * pre; g_cu_acc[th][2] += 1.0;
    }
    double s = 0.0;
    if (g_corners_on) {
        const bool at12 = at_stop && row == PUZZLE_SIDE - 4;
        const int orient = ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) : -1;
        s += g_lambda_corners * g_corner_u
           * (double)tc_step_sum(orient, t->used, t->rtop, at12);
    }
    if (g_lambda_reserve > 0.0 && g_top_n)
        s -= g_lambda_reserve * g_corner_u * (double)(g_top_n - top_free(t->used));
    if (g_exin_bias) s += g_lambda_exin * g_corner_u * exin_bonus(t, row);
    return s;
}

/* The emitted board's used set and exposed tops, for the stop-row report. */
static uint8_t corner_emit_code(const BeamEntry *parent, const RowChoice *mv,
                                int row, int orient)
{
    uint64_t used[4];
    uint8_t rtop[PUZZLE_SIDE];
    memcpy(used, parent->used, sizeof used);
    rtop[0] = g_cur_left->p[row]->top;
    for (int i = 0; i < EDGE_LEN; i++) {
        used_set(used, g_cat[mv->ci[i]].piece_id);
        rtop[1 + i] = g_cat[mv->ci[i]].top;
    }
    used_set(used, g_edge_term[mv->rterm].piece_id);
    rtop[PUZZLE_SIDE - 1] = g_edge_term[mv->rterm].top;
    return tc_board_code(orient, used, rtop, row == PUZZLE_SIDE - 4);
}

/* ====================== end top-corner supply ============================== */

/* Score a child whose one-row lookahead already passed, from the three counts
   the lookahead returned. The only formula in the program: every caller reaches
   the score through here.

       log(nA) + log1p(fB) + log1p(fC) = log(nA * (1+fB) * (1+fC))

   is an identity in R, so the product form is the same objective with one log
   instead of three. All three factors are positive integers -- nA >= 1 because a
   cell exists only if it holds records, and both fan-outs are non-zero by the
   gate -- so the product is >= 4, and even the absurd upper bound of the whole
   database squared is 9.2e21, nowhere near overflowing a double.

   The two forms differ by a few ulp: measured over 400 k triples drawn from the
   live ranges, at most 7.1e-15 absolute (2.8e-16 relative), and all 400 k round
   to the SAME float -- which is what the score is stored as. So this is not a
   numerical change in any sense the search can see; it is only formally not
   bit-identical, since a double difference of 1e-15 can in principle land the
   sum on the far side of a float rounding boundary. */
static inline float score_scanned(const BeamEntry *t, int row,
                                  uint32_t nA, uint64_t fB, uint64_t fC) {
    double s = log((double)nA * (1.0 + (double)fB) * (1.0 + (double)fC))
               + color_term(t, row);
    if (g_aux_on) s += aux_term(t, row, false, s);
    return (float)s;
}

/* The stop row has no lookahead, so the colour term alone ranks it. */
static inline float score_stop(const BeamEntry *t, int row) {
    double s = color_term(t, row);
    if (g_aux_on) s += aux_term(t, row, true, s);
    return (float)s;
}

/* Does the lookahead apply the dead-start test (lb_any_free on the next row's
   column-1 cell) to a child of `row`? That cell's left colour is the left
   border's, fixed for the configuration, and its bottom is the child's column-1
   top, so before row+1 is chosen it already needs an unused inner piece with
   exactly those two colours: every A record of the next row starts with one.
   When none is left, the next row has no child -- an exact death that the
   chain counts cannot see, since they ignore which pieces are used. Measured on
   the hand beam at K = 10,000 (1.85 M children labelled by exhaustive search):
   7% of the kept beam at row 5, 23% at row 8, 38% at row 10, and not one of
   them completed the next row.

   Exact for every row below the stop row. The one exception is the row under
   the stop row with --incomplete_top: the stop row may then be a B+C partial
   (try_BC, no column 1) or take its one break at column 1 (bt_may_break). No
   clue sits in column 1 (init_clue_tables asserts it); reserved clue pieces
   count as used, which is right, since each is bound to its own cell.

   Not at the backtrack row under --backtrack_unlock_right H,U with U <= N:
   each root gives back its band pieces of rows U..N before the backtracker
   fills row N+1, so a piece counted as used here may be free there. */
static inline bool dead_start_checked(int row) {
    if (g_unlock_right && g_backtrack_row && g_unlock_row <= g_backtrack_row
        && (uint32_t)row == g_backtrack_row) return false;
    return (uint32_t)row + 1 < g_stop_row || !g_incomplete_top;
}

/* Full scoring for a child that already exists: the same gate as
   child_lookahead plus try_A's dead-start test, read off the materialized
   frontier instead of the chunks. */
static bool score_child(const BeamEntry *t, int row, float *out) {
    const uint8_t *rt = t->rtop;
    for (int c = 1; c <= EDGE_LEN; c++) if (!color_is_inner(rt[c])) return false;
    if (!color_is_edge_iface(rt[15])) return false;

    int la = g_cur_left->right[row + 1];
    if (!color_is_inner(la)) return false;
    if (dead_start_checked(row) && !lb_any_free(la, rt[1], t->used)) return false;
    const Cell *cA = g_db[INNER_IDX(la)][INNER_IDX(rt[1])][INNER_IDX(rt[2])]
                         [INNER_IDX(rt[3])][INNER_IDX(rt[4])][rt[5]];
    if (!cA) return false;
    uint64_t fB = db_seg_fanout(rt[6], rt[7], rt[8], rt[9], rt[10]);
    if (fB == 0) return false;
    uint64_t fC = db_seg_fanout(rt[11], rt[12], rt[13], rt[14], rt[15]);
    if (fC == 0) return false;

    *out = score_scanned(t, row, cA->n, fB, fC);
    return true;
}

/* score_child's lookahead, run BEFORE the child exists.
 *
 * The tops a row exposes upward follow from the chosen chunks alone -- commit_row
 * sets new_top[1+i] = g_cat[ci[i]].top and new_top[15] = term->top, and reads
 * nothing else from the parent -- so every one of score_child's early returns can
 * be decided without materializing anything. That is worth hoisting: the gate is
 * an exact one-row death test, and a candidate dying on it used to pay a whole
 * BeamEntry copy, commit_row's counter updates and a parity scan first.
 *
 * The three counts the score needs come back with it, so the caller does not
 * repeat the lookups -- one g_db probe into a 261 MB pointer array plus two
 * g_fanout probes, which are the expensive part of scoring a child.
 *
 * score_child's one used-aware test, the dead start (dead_start_checked), is
 * not here: it depends only on the A chain's first top and on the pieces used,
 * so try_A applies it once per A record, B chain and C chain instead of once
 * per scored candidate. */
static inline bool child_lookahead(const uint16_t ci[EDGE_LEN], uint8_t rterm, int row,
                                   uint32_t *nA_out, uint64_t *fB_out, uint64_t *fC_out) {
    uint8_t tp[PUZZLE_SIDE];
    tp[0] = 0;                                   /* col 0 is the border; unread here */
    for (int i = 0; i < EDGE_LEN; i++) tp[1+i] = g_cat[ci[i]].top;
    tp[15] = g_edge_term[rterm].top;

    for (int c = 1; c <= EDGE_LEN; c++) if (!color_is_inner(tp[c])) return false;
    if (!color_is_edge_iface(tp[15])) return false;

    int la = g_cur_left->right[row + 1];
    if (!color_is_inner(la)) return false;
    const Cell *cA = g_db[INNER_IDX(la)][INNER_IDX(tp[1])][INNER_IDX(tp[2])]
                         [INNER_IDX(tp[3])][INNER_IDX(tp[4])][tp[5]];
    if (!cA) return false;
    uint64_t fB = db_seg_fanout(tp[6], tp[7], tp[8], tp[9], tp[10]);
    if (fB == 0) return false;
    uint64_t fC = db_seg_fanout(tp[11], tp[12], tp[13], tp[14], tp[15]);
    if (fC == 0) return false;

    *nA_out = cA->n; *fB_out = fB; *fC_out = fC;
    return true;
}

static inline uint64_t frontier_sig(const BeamEntry *b) {
    uint64_t h = 0x6BEA6BEA6BEA6BEAULL, w;
    /* Orientation joins the hash, or two boards that differ only in which clue
       set they owe would dedup into one and the loser's lineage would vanish
       silently. Guarded so the no-clue signature is unchanged. */
    if (g_clue_mask) h = splitmix64(h ^ (uint64_t)b->flags);
    memcpy(&w, &b->rtop[0], 8); h = splitmix64(h ^ w);
    memcpy(&w, &b->rtop[8], 8); h = splitmix64(h ^ w);
    for (int k = 0; k < 4; k++) h = splitmix64(h ^ b->used[k]);
    return h ? h : 1;
}

/* -- Beam expansion --------------------------------------------------------- */

static bool g_pool_clip_warned = false;

static bool expand_prepare(Expand *e, const BeamEntry *p, uint32_t pi, int row, bool at_stop) {
    e->parent = p; e->parent_idx = pi; e->row = row; e->at_stop = at_stop;

    /* The exact used-mask test (masks_intersect4) in try_A / pick_segB /
       pick_segC is the sole, authoritative availability check. */
    int la = g_cur_left->right[row];
    if (!color_is_inner(la)) return false;
    e->la_A = la;
    const uint8_t *rt = p->rtop;
    for (int c = 1; c <= EDGE_LEN; c++) if (!color_is_inner(rt[c])) return false;
    if (!color_is_edge_iface(rt[15])) return false;

    e->cA = g_db[INNER_IDX(la)][INNER_IDX(rt[1])][INNER_IDX(rt[2])]
                [INNER_IDX(rt[3])][INNER_IDX(rt[4])][rt[5]];
    return e->cA != NULL;
}

/* Buffered pool append: one atomic reservation per POOL_BATCH children. */
static inline void pool_flush(BeamCtx *ctx, Scratch *sc) {
    if (!sc->buf_n) return;
    uint64_t pos;
    #pragma omp atomic capture
    { pos = ctx->pool_n; ctx->pool_n += sc->buf_n; }
    uint64_t nput = 0;
    if (pos < ctx->pool_cap) {
        nput = sc->buf_n;
        if (pos + nput > ctx->pool_cap) nput = ctx->pool_cap - pos;
        memcpy(&ctx->pool[pos], sc->buf, (size_t)nput * sizeof(PoolEntry));
    }
    if (nput < sc->buf_n && !g_pool_clip_warned) {
        g_pool_clip_warned = true;
        fprintf(stderr, "[warn] candidate pool full (cap %" PRIu64 "); surplus children dropped"
                        " -- consider a larger --pool_factor\n", ctx->pool_cap);
    }
    sc->buf_n = 0;
}
/* ...with the signature supplied, for the --bc_window path, which must remember
   a candidate's signature while it keeps looking for a better sibling (the
   scratch board it was computed from is overwritten by the next candidate). */
static inline void pool_append_sig(BeamCtx *ctx, Scratch *sc, uint64_t sig,
                                   uint32_t parent_idx, float score, const RowChoice *mv,
                                   uint8_t flags) {
    PoolEntry *pe = &sc->buf[sc->buf_n++];
    pe->score = score; pe->parent = parent_idx; pe->sig = sig; pe->mv = *mv;
    pe->flags = flags;
    if (sc->buf_n == POOL_BATCH) pool_flush(ctx, sc);
}
static inline void pool_append(BeamCtx *ctx, Scratch *sc, const BeamEntry *t,
                               uint32_t parent_idx, float score, const RowChoice *mv) {
    pool_append_sig(ctx, sc, frontier_sig(t), parent_idx, score, mv, t->flags);
}

/* Decode segment B record jb at cell cB; returns true and fills ciB/la_C for the
   first record that decodes and passes the exact forbid-mask test. bottoms = the
   five raw bottom colors of segment B (= the cell key, p->rtop[6..10]). */
static inline bool pick_segB(const Cell *cB, uint32_t jb, const uint8_t bottoms[],
                             const uint64_t forbid[4], uint16_t ciB[CHAIN_LEN],
                             int la_B, int *la_C_out) {
    uint32_t w = rec_load(cB->rec, jb, g_rec_bytes_inner);
    uint8_t f[CHAIN_LEN]; unpack_inner(w, f, g_lb_bits);
    uint64_t mask[4] = {0,0,0,0};
    if (!decode_inner_chain(f, CHAIN_LEN, la_B, bottoms, ciB, mask, forbid)) return false;
    if (masks_intersect4(forbid, mask)) return false;
    *la_C_out = g_cat[ciB[CHAIN_LEN-1]].right;
    return true;
}

/* Decode segment C record jc (4 inner + terminal) at cell cC. bottoms = the four
   inner bottom colors (p->rtop[11..14]); the terminal is recovered from its index
   within the per-left bucket of the 4th inner's exposed right color. */
static inline bool pick_segC(const Cell *cC, uint32_t jc, const uint8_t bottoms[],
                             const uint64_t forbid[4], uint16_t ciC[CHAIN_LEN-1],
                             int la_C, uint8_t *rterm_out) {
    uint32_t w = rec_load(cC->rec, jc, g_rec_bytes_edge);
    uint8_t f4[CHAIN_LEN-1]; int term_k; unpack_edge(w, f4, &term_k, g_lb_bits, g_term_bits);
    uint64_t mask[4] = {0,0,0,0};
    if (!decode_inner_chain(f4, CHAIN_LEN-1, la_C, bottoms, ciC, mask, forbid)) return false;
    int cl = g_cat[ciC[CHAIN_LEN-2]].right;          /* terminal's required left color */
    if (cl < 0 || cl >= NUM_COLORS_TOTAL || term_k >= g_edge_term_by_left_n[cl]) return false;
    int t = g_edge_term_by_left[cl][term_k];
    const Oriented *term = &g_edge_term[t];
    mask[term->piece_id >> 6] |= piece_bit(term->piece_id);
    if (masks_intersect4(forbid, mask)) return false;
    *rterm_out = (uint8_t)t;
    return true;
}

/* Segment-B cell for a decoded A chain (la_B = A's exposed right color). */
static inline const Cell *segB_cell(const BeamEntry *p, int la_B) {
    const uint8_t *rt = p->rtop;
    return g_db[INNER_IDX(la_B)][INNER_IDX(rt[6])][INNER_IDX(rt[7])]
               [INNER_IDX(rt[8])][INNER_IDX(rt[9])][rt[10]];
}

/* OR the inner pieces of a decoded chain into a mask. */
static inline void mask_of_chain(const uint16_t ci[CHAIN_LEN], int count, uint64_t mask[4]) {
    mask[0]=mask[1]=mask[2]=mask[3]=0;
    for (int i = 0; i < count; i++) { uint16_t pid = g_cat[ci[i]].piece_id; mask[pid>>6] |= piece_bit(pid); }
}

/* Exact startup feasibility for the two lower corner clues.  The row-1 pins are
   TOPCOLOR constraints in segment A (col 2) and C (col 13).  This walk uses the
   same complete database cells and exact used masks as the beam, but stops at the
   first full A+B+C row.  It therefore has no false negatives from quotas, promise
   ordering, or CLUE_SEG_CAP. */
static inline bool chain_pin_ok(const uint16_t ci[], int count, int pin_idx,
                                int pin_kind, uint16_t pin_val) {
    if (pin_idx < 0) return true;
    if (pin_idx >= count) return false;
    if (pin_kind == PIN_PIECE) return ci[pin_idx] == pin_val;
    return g_cat[ci[pin_idx]].top == pin_val;
}

static void border_used_mask(const BottomOrder *bot, const LeftOrder *lft,
                             uint64_t used[4]) {
    for (int k = 0; k < 4; k++) used[k] = bot->used[k] | lft->used[k];
    used_set(used, g_cTR.piece_id);
    for (int k = 0; k < CLUE_N; k++) {
        if (!clue_on(k)) continue;
        for (int o = 0; o < 4; o++)
            if (g_clue_orients & (1u << o)) used_set(used, g_clue[o][k].piece);
    }
}

static bool row1_corner_compatible(const BottomOrder *bot, const LeftOrder *lft) {
    if (!(g_clue_mask & CLUE_CORNERS)) return true;

    const int la_A = lft->right[1];
    const int *rt = bot->rtop0;
    uint8_t bt[PUZZLE_SIDE];
    for (int c = 0; c < PUZZLE_SIDE; c++) bt[c] = (uint8_t)rt[c];
    if (!color_is_inner(la_A)) return false;
    for (int c = 1; c <= EDGE_LEN; c++) if (!color_is_inner(rt[c])) return false;
    if (!color_is_edge_iface(rt[15])) return false;

    const Cell *cA = g_db[INNER_IDX(la_A)][INNER_IDX(rt[1])][INNER_IDX(rt[2])]
                         [INNER_IDX(rt[3])][INNER_IDX(rt[4])][rt[5]];
    if (!cA) return false;

    uint64_t used0[4];
    border_used_mask(bot, lft, used0);

    for (int o = 0; o < 4; o++) {
        if (!(g_clue_orients & (1u << o))) continue;
        int pin_idx[3], pin_kind[3]; uint16_t pin_val[3];
        if (!clue_pins_for(1, o, pin_idx, pin_kind, pin_val)) continue;

        for (uint32_t ja = 0; ja < cA->n; ja++) {
            uint32_t wa = rec_load(cA->rec, ja, g_rec_bytes_inner);
            uint8_t fa[CHAIN_LEN]; unpack_inner(wa, fa, g_lb_bits);
            uint16_t A[CHAIN_LEN]; uint64_t mA[4] = {0,0,0,0};
            if (!decode_inner_chain(fa, CHAIN_LEN, la_A, bt + 1,
                                    A, mA, used0)) continue;
            if (masks_intersect4(used0, mA)
                || !chain_pin_ok(A, CHAIN_LEN, pin_idx[0], pin_kind[0], pin_val[0]))
                continue;

            uint64_t fA[4] = { used0[0]|mA[0], used0[1]|mA[1],
                               used0[2]|mA[2], used0[3]|mA[3] };
            int la_B = g_cat[A[CHAIN_LEN-1]].right;
            if (!color_is_inner(la_B)) continue;
            const Cell *cB = g_db[INNER_IDX(la_B)][INNER_IDX(rt[6])][INNER_IDX(rt[7])]
                                 [INNER_IDX(rt[8])][INNER_IDX(rt[9])][rt[10]];
            if (!cB) continue;

            for (uint32_t jb = 0; jb < cB->n; jb++) {
                uint16_t B[CHAIN_LEN]; int la_C;
                if (!pick_segB(cB, jb, bt + 6, fA, B, la_B, &la_C))
                    continue;
                if (!chain_pin_ok(B, CHAIN_LEN, pin_idx[1], pin_kind[1], pin_val[1])
                    || !color_is_inner(la_C)) continue;

                uint64_t mB[4], fB[4];
                mask_of_chain(B, CHAIN_LEN, mB);
                for (int k = 0; k < 4; k++) fB[k] = fA[k] | mB[k];
                const Cell *cC = g_db[INNER_IDX(la_C)][INNER_IDX(rt[11])][INNER_IDX(rt[12])]
                                     [INNER_IDX(rt[13])][INNER_IDX(rt[14])][rt[15]];
                if (!cC) continue;

                for (uint32_t jc = 0; jc < cC->n; jc++) {
                    uint16_t C[CHAIN_LEN-1]; uint8_t rterm;
                    if (!pick_segC(cC, jc, bt + 11, fB,
                                   C, la_C, &rterm)) continue;
                    if (!chain_pin_ok(C, CHAIN_LEN-1, pin_idx[2],
                                      pin_kind[2], pin_val[2])) continue;
                    (void)rterm;
                    return true;
                }
            }
        }
    }
    return false;
}

static void corner_compat_cache_init(size_t nb) {
    free(g_corner_compat_cache);
    g_corner_compat_cache = NULL;
    g_corner_compat_nb = nb;
    if (!nb || !(g_clue_mask & CLUE_CORNERS)) return;
    if (g_left_n) {
        for (size_t i = 1; i < g_left_n; i++)
            if (memcmp(g_lefts[i].used, g_lefts[0].used,
                       sizeof g_lefts[i].used) != 0)
                fatal("corner-clue cache assumes fixed-mode left orders are "
                      "permutations of one piece set");
    }
    if (nb > SIZE_MAX / NUM_COLORS_TOTAL)
        fatal("corner-clue compatibility cache size overflow");
    g_corner_compat_cache = xmalloc(nb * NUM_COLORS_TOTAL);
    memset(g_corner_compat_cache, -1, nb * NUM_COLORS_TOTAL);
}

static bool row1_corner_compatible_cached(size_t b_idx, const BottomOrder *bot,
                                          const LeftOrder *lft) {
    if (!g_corner_compat_cache) return true;
    if (b_idx >= g_corner_compat_nb) fatal("internal: corner cache bottom index");
    int la = lft->right[1];
    if (la < 0 || la >= NUM_COLORS_TOTAL) return false;
    int8_t *slot = &g_corner_compat_cache[b_idx * NUM_COLORS_TOTAL + (size_t)la];
    if (*slot < 0) *slot = row1_corner_compatible(bot, lft) ? 1 : 0;
    return *slot != 0;
}

/* g_lefts is already sorted by its fan-out rank.  Stable
   compaction retains that order while dropping columns that cannot satisfy both
   row-1 corner-clue colors.  A bottom with no survivors is thereby eliminated
   before a beam workspace is touched. */
static size_t clue_filter_ranked_lefts(size_t b_idx, const BottomOrder *bot,
                                       size_t ordinary_viable) {
    g_border_stats.bottoms_ranked++;
    g_border_stats.columns_ordinary_viable += ordinary_viable;
    const bool clues = (g_clue_mask & CLUE_CORNERS) != 0;
    if (!clues && !g_corners_on) {
        g_border_stats.columns_clue_compatible += ordinary_viable;
        return ordinary_viable;
    }

    if (g_left_filter_cap < g_left_n) {
        g_left_filter_buf = xrealloc(g_left_filter_buf,
                                     g_left_n * sizeof(*g_left_filter_buf));
        g_left_filter_cap = g_left_n;
    }

    size_t out = 0, corner_dead = 0;
    /* Compatible ordinary-viable entries go first.  Rejected viable entries are
       retained after them, and the ordinary-dead suffix follows unchanged.  The
       next bottom therefore still ranks the complete, uncorrupted left-order set.
       Under --lambda_corners a column must also end in a pair some TL block can
       use: the column fixes (0,14) and (0,13), so any other column can never
       place the (13,2) clue legally. */
    for (size_t i = 0; i < ordinary_viable; i++) {
        if (clues && !row1_corner_compatible_cached(b_idx, bot, &g_lefts[i])) continue;
        if (!g_corners_on || tc_left_ok(&g_lefts[i])) g_left_filter_buf[out++] = g_lefts[i];
        else corner_dead++;
    }
    size_t tail = out;
    for (size_t i = 0; i < ordinary_viable; i++)
        if ((clues && !row1_corner_compatible_cached(b_idx, bot, &g_lefts[i]))
            || (g_corners_on && !tc_left_ok(&g_lefts[i])))
            g_left_filter_buf[tail++] = g_lefts[i];
    g_tc_columns_dead += corner_dead;
    for (size_t i = ordinary_viable; i < g_left_n; i++)
        g_left_filter_buf[tail++] = g_lefts[i];
    if (tail != g_left_n) fatal("internal: clue column partition lost entries");
    memcpy(g_lefts, g_left_filter_buf, g_left_n * sizeof(*g_lefts));

    g_border_stats.columns_clue_compatible += out;
    if (!out) g_border_stats.bottoms_no_clue_column++;
    return out;
}

/* A+C partials (--incomplete_top): segment B is missing, so segment C has lost
   its left key -- B's exposed right color -- and every inner color is a
   candidate. Its bottom rt[11..15] is still pinned by the parent and the right
   edge still falls out of the cell, so this is the ordinary pick_segC scan run
   once per possible left color, against forbid = parent's used set plus segment
   A. One db_seg_fanout() load is the count over all 17 lefts, so a zero there
   skips the whole walk. */
static void emit_AC_partials(const BeamCtx *ctx, const BeamEntry *p, RowChoice *mv,
                             int row, const uint64_t forbid[4]) {
    const uint8_t *rt = p->rtop;
    if (db_seg_fanout(rt[11], rt[12], rt[13], rt[14], rt[15]) == 0) return;
    for (int lci = 0; lci < DIM_INNER && !g_stop; lci++) {
        const Cell *cC = g_db[lci][INNER_IDX(rt[11])][INNER_IDX(rt[12])]
                             [INNER_IDX(rt[13])][INNER_IDX(rt[14])][rt[15]];
        if (!cC) continue;
        for (uint32_t jc = 0; jc < cC->n; jc++) {
            uint16_t ciC[CHAIN_LEN-1]; uint8_t rterm;
            if (!pick_segC(cC, jc, rt + 11, forbid, ciC, lci + COLOR_MIN, &rterm)) continue;
            memcpy(&mv->ci[2*CHAIN_LEN], ciC, (CHAIN_LEN-1) * sizeof(uint16_t));
            mv->rterm = rterm;
            emit_incomplete(ctx, p, mv, row, ROWMASK_AC);
        }
    }
}

/* B+C and B-only partials (--incomplete_top): segment A is missing, so B has
   lost its left key and every inner colour is a candidate; C chains off B as
   usual. Driven per PARENT rather than per A record, so it also covers parents
   whose segment-A cell is empty or wholly conflicted. */
static void try_BC(const BeamCtx *ctx, const BeamEntry *p, int row) {
    const uint8_t *rt = p->rtop;
    /* Only B's and C's bottoms constrain such a board: rt[1..5] lie under the
       hole and the border column's color is irrelevant once A is gone. */
    for (int c = 6; c <= 14; c++) if (!color_is_inner(rt[c])) return;
    if (!color_is_edge_iface(rt[15])) return;
    if (db_seg_fanout(rt[6], rt[7], rt[8], rt[9], rt[10]) == 0) return;

    RowChoice mv;
    for (int lbi = 0; lbi < DIM_INNER && !g_stop; lbi++) {
        const Cell *cB = g_db[lbi][INNER_IDX(rt[6])][INNER_IDX(rt[7])]
                             [INNER_IDX(rt[8])][INNER_IDX(rt[9])][rt[10]];
        if (!cB) continue;
        for (uint32_t jb = 0; jb < cB->n && !g_stop; jb++) {
            uint16_t ciB[CHAIN_LEN]; int la_C;
            if (!pick_segB(cB, jb, rt + 6, p->used, ciB, lbi + COLOR_MIN, &la_C)) continue;
            if (!color_is_inner(la_C)) continue;
            memcpy(&mv.ci[CHAIN_LEN], ciB, CHAIN_LEN * sizeof(uint16_t));
            emit_incomplete(ctx, p, &mv, row, PARTMASK_B);
            const Cell *cC = g_db[INNER_IDX(la_C)][INNER_IDX(rt[11])][INNER_IDX(rt[12])]
                                 [INNER_IDX(rt[13])][INNER_IDX(rt[14])][rt[15]];
            if (!cC) continue;
            uint64_t maskB[4], forbidB[4];
            mask_of_chain(ciB, CHAIN_LEN, maskB);
            for (int k = 0; k < 4; k++) forbidB[k] = p->used[k] | maskB[k];
            for (uint32_t jc = 0; jc < cC->n; jc++) {
                uint16_t ciC[CHAIN_LEN-1]; uint8_t rterm;
                if (!pick_segC(cC, jc, rt + 11, forbidB, ciC, la_C, &rterm)) continue;
                memcpy(&mv.ci[2*CHAIN_LEN], ciC, (CHAIN_LEN-1) * sizeof(uint16_t));
                mv.rterm = rterm;
                emit_incomplete(ctx, p, &mv, row, ROWMASK_BC);
            }
        }
    }
}

/* One (parent, orientation) expansion of a row that carries clues. Every segment
   goes through the pinned walk -- the same walk that provably reproduces a
   database cell when unpinned -- so pinned and free segments share one path and
   a pinned segment A does not need the parent's A cell to exist at all (no
   stored chain holds a clue piece). Clue rows are few and heavily constrained,
   so giving up the cell's fan-out promise ordering here costs little.

   Every loop level spends budget, not just the outermost: quota only falls on
   ACCEPTED children, so a parent whose candidates all fail parity or the
   lookahead would otherwise walk the full nA x nB x nC x terminals product --
   up to 10^9 with a free segment at the 1024 cap. */
static void expand_clued(BeamCtx *ctx, const BeamEntry *p, uint32_t pi, int row,
                         bool at_stop, Scratch *sc, uint32_t quota, uint64_t budget,
                         int orient, const int pin_idx[3], const int pin_kind[3],
                         const uint16_t pin_val[3]) {
    const uint8_t *rt = p->rtop;
    int la_A = g_cur_left->right[row];
    if (!color_is_inner(la_A)) return;
    for (int c = 1; c <= EDGE_LEN; c++) if (!color_is_inner(rt[c])) return;
    if (!color_is_edge_iface(rt[15])) return;

    BeamEntry *t = &sc->tmp;
    RowChoice mv;
    const uint8_t oflags = (uint8_t)(orient | FLAG_ORIENT_SET);

    int nA = enumerate_pinned_segment(la_A, rt + 1, CHAIN_LEN, pin_idx[0], pin_kind[0], pin_val[0],
                                      p->used, sc->seg[0], CLUE_SEG_CAP);
    if (g_clue_debug) {
        #pragma omp atomic
        g_dbg_nA[row] += nA;
        #pragma omp atomic
        g_dbg_calls[row] += 1;
    }
    for (int ia = 0; ia < nA && quota > 0 && budget > 0; ia++) {
        const uint16_t *A = sc->seg[0][ia];
        uint64_t mA[4], fA[4];
        mask_of_chain(A, CHAIN_LEN, mA);
        for (int k = 0; k < 4; k++) fA[k] = p->used[k] | mA[k];
        int la_B = g_cat[A[CHAIN_LEN-1]].right;
        if (!color_is_inner(la_B)) continue;
        budget--;

        int nB = enumerate_pinned_segment(la_B, rt + 6, CHAIN_LEN, pin_idx[1], pin_kind[1], pin_val[1],
                                          fA, sc->seg[1], CLUE_SEG_CAP);
        if (g_clue_debug) { 
            #pragma omp atomic
            g_dbg_nB[row] += nB; }
        for (int ib = 0; ib < nB && quota > 0 && budget > 0; ib++) {
            budget--;
            const uint16_t *B = sc->seg[1][ib];
            uint64_t mB[4], fB[4];
            mask_of_chain(B, CHAIN_LEN, mB);
            for (int k = 0; k < 4; k++) fB[k] = fA[k] | mB[k];
            int la_C = g_cat[B[CHAIN_LEN-1]].right;
            if (!color_is_inner(la_C)) continue;

            int nC = enumerate_pinned_segment(la_C, rt + 11, CHAIN_LEN-1, pin_idx[2], pin_kind[2], pin_val[2],
                                              fB, sc->seg[2], CLUE_SEG_CAP);
            if (g_clue_debug) {
                #pragma omp atomic
                g_dbg_nC[row] += nC;
            }
            for (int ic = 0; ic < nC && quota > 0 && budget > 0; ic++) {
                budget--;
                const uint16_t *C = sc->seg[2][ic];
                uint64_t mC[4], fC[4];
                mask_of_chain(C, CHAIN_LEN-1, mC);
                for (int k = 0; k < 4; k++) fC[k] = fB[k] | mC[k];
                int cl = g_cat[C[CHAIN_LEN-2]].right;
                if (cl < 0 || cl >= NUM_COLORS_TOTAL) continue;
                /* The right edge is not searched: it falls out of whichever
                   terminal matches C's exposed right and the frontier below. */
                for (int kt = 0; kt < g_edge_term_by_left_n[cl] && quota > 0 && budget > 0; kt++) {
                    budget--;
                    int ti = g_edge_term_by_left[cl][kt];
                    const Oriented *term = &g_edge_term[ti];
                    if (term->bottom != rt[15]) continue;
                    uint16_t tp = term->piece_id;
                    if (fC[tp >> 6] & piece_bit(tp)) continue;

                    memcpy(&mv.ci[0],           A, CHAIN_LEN * sizeof(uint16_t));
                    memcpy(&mv.ci[CHAIN_LEN],   B, CHAIN_LEN * sizeof(uint16_t));
                    memcpy(&mv.ci[2*CHAIN_LEN], C, (CHAIN_LEN-1) * sizeof(uint16_t));
                    mv.rterm = (uint8_t)ti;

                    *t = *p; commit_row(t, row, &mv);
                    t->flags = oflags;          /* before pool_append: it hashes flags */
                    if (!parity_ok(t)) continue;
                    if (g_exhaust_inner && !exin_child_ok(t, row, sc)) continue;
                    float score;
                    if (at_stop) {
                        score = score_stop(t, row);
                    } else if (!score_child(t, row, &score)) {
                        continue;
                    }
                    pool_append(ctx, sc, t, pi, score, &mv);
                    quota--;
                }
            }
        }
    }
}

/* Clue handling for one parent on a row that carries clues; returns whether the
   parent may ALSO expand normally.

   A board is unassigned until it places its first clue, then owes that
   orientation's remaining clues for life. An unassigned board may defer only
   while some enabled orientation still has its first clue ahead of this row;
   past that point it can never satisfy any orientation, so it stops producing
   children and falls out of the beam. */
static bool expand_clue_row(BeamCtx *ctx, const BeamEntry *p, uint32_t pi, int row,
                            bool at_stop, Scratch *sc, uint32_t quota, uint64_t budget) {
    int pin_idx[3], pin_kind[3]; uint16_t pin_val[3];
    if (ENTRY_HAS_ORIENT(p)) {
        int o = ENTRY_ORIENT(p);
        if (!clue_pins_for(row, o, pin_idx, pin_kind, pin_val)) return true;   /* nothing due */
        expand_clued(ctx, p, pi, row, at_stop, sc, quota, budget, o, pin_idx, pin_kind, pin_val);
        return false;
    }
    for (int o = 0; o < 4; o++) {
        if (!(g_clue_orients & (1u << o))) continue;
        if (!clue_pins_for(row, o, pin_idx, pin_kind, pin_val)) continue;
        expand_clued(ctx, p, pi, row, at_stop, sc, quota, budget, o, pin_idx, pin_kind, pin_val);
    }
    return row < g_clue_last_assign;
}

/* Expand one segment-A record into pool entries. Beam rows keep one child per A
   record: the first conflict-free C under the first workable of up to B_TRY
   conflict-free B chains. The stop row emits every conflict-free completion
   until the work item's quota is spent. */
/* --exhaust_inner_color with the bias on: the first L slice-local records of a
   parent slice (global index sl + m * stride) that decode against the parent,
   in order of their marked faces (stable: ties keep the cell's fan-out order),
   into ord[]. Returns how many. Records that do not decode would be dropped by
   try_A anyway. */
static uint32_t exin_order_A(const Expand *e, uint32_t sl, uint32_t stride, uint32_t L, uint16_t *ord) {
    const BeamEntry *p = e->parent;
    const uint8_t *rt = p->rtop;
    uint16_t cnt[4 * CHAIN_LEN + 2] = {0};
    uint8_t  fz[EXIN_A_LOOK_MAX];
    uint16_t ok[EXIN_A_LOOK_MAX];
    uint32_t n = 0;
    for (uint32_t m = 0; m < L; m++) {
        const uint32_t j = sl + m * stride;
        uint32_t w = rec_load(e->cA->rec, j, g_rec_bytes_inner);
        uint8_t fA[CHAIN_LEN]; unpack_inner(w, fA, g_lb_bits);
        uint16_t ciA[CHAIN_LEN]; uint64_t maskA[4] = {0,0,0,0};
        if (!decode_inner_chain(fA, CHAIN_LEN, e->la_A, rt + 1, ciA, maskA, p->used)) continue;
        if (masks_intersect4(p->used, maskA)) continue;
        int f = 0;
        for (int i = 0; i < CHAIN_LEN; i++) f += exin_faces(&g_cat[ciA[i]]);
        ok[n] = (uint16_t)m; fz[n] = (uint8_t)f; cnt[f]++; n++;
    }
    /* counting sort, most marked faces first */
    uint32_t start[4 * CHAIN_LEN + 2], pos = 0;
    for (int f = 4 * CHAIN_LEN + 1; f >= 0; f--) { start[f] = pos; pos += cnt[f]; }
    for (uint32_t i = 0; i < n; i++) ord[start[fz[i]]++] = ok[i];
    return n;
}

static void try_A(Expand *e, BeamCtx *ctx, uint32_t j, Scratch *sc) {
    const BeamEntry *p = e->parent;
    const uint8_t *rt = p->rtop;
    uint32_t w = rec_load(e->cA->rec, j, g_rec_bytes_inner);
    uint8_t fA[CHAIN_LEN]; unpack_inner(w, fA, g_lb_bits);
    uint16_t ciA[CHAIN_LEN]; uint64_t maskA[4] = {0,0,0,0};
    if (!decode_inner_chain(fA, CHAIN_LEN, e->la_A, rt + 1, ciA, maskA, p->used)) return;  /* bottoms rt[1..5] */
    if (masks_intersect4(p->used, maskA)) return;

    e->budget--;                                   /* a real decode attempt */

    int la_B = g_cat[ciA[CHAIN_LEN-1]].right;
    const Cell *cB = color_is_inner(la_B) ? segB_cell(p, la_B) : NULL;
    /* No B cell at all. Below the stop row that kills the child; at the stop row
       a missing B is exactly what an A+C partial records, so fall through. */
    if (!cB && !(e->at_stop && beam_partials())) return;

    uint64_t forbidA[4] = { p->used[0]|maskA[0], p->used[1]|maskA[1],
                            p->used[2]|maskA[2], p->used[3]|maskA[3] };
    BeamEntry *t = &sc->tmp;
    RowChoice mv;
    memcpy(&mv.ci[0], ciA, CHAIN_LEN * sizeof(uint16_t));

    if (e->at_stop) {
        for (uint32_t jb = 0; cB && jb < cB->n && e->quota > 0; jb++) {
            uint16_t ciB[CHAIN_LEN]; int la_C;
            if (!pick_segB(cB, jb, rt + 6, forbidA, ciB, la_B, &la_C)) continue;
            memcpy(&mv.ci[CHAIN_LEN], ciB, CHAIN_LEN * sizeof(uint16_t));
            if (!color_is_inner(la_C)) {
                if (beam_partials()) emit_incomplete(ctx, p, &mv, e->row, ROWMASK_AB);
                continue;
            }
            const Cell *cC = g_db[INNER_IDX(la_C)][INNER_IDX(rt[11])][INNER_IDX(rt[12])]
                                 [INNER_IDX(rt[13])][INNER_IDX(rt[14])][rt[15]];
            if (!cC) {
                if (beam_partials()) emit_incomplete(ctx, p, &mv, e->row, ROWMASK_AB);
                continue;
            }
            uint64_t maskB[4], forbidB[4];
            mask_of_chain(ciB, CHAIN_LEN, maskB);
            for (int k = 0; k < 4; k++) forbidB[k] = forbidA[k] | maskB[k];
            bool ab_full = false;
            for (uint32_t jc = 0; jc < cC->n && e->quota > 0; jc++) {
                uint16_t ciC[CHAIN_LEN-1]; uint8_t rterm;
                if (!pick_segC(cC, jc, rt + 11, forbidB, ciC, la_C, &rterm)) continue;
                memcpy(&mv.ci[2*CHAIN_LEN], ciC, (CHAIN_LEN-1) * sizeof(uint16_t));
                mv.rterm = rterm;
                *t = *p; commit_row(t, e->row, &mv);
                if (!parity_ok(t)) continue;
                if (g_exhaust_inner && !exin_child_ok(t, e->row, sc))
                    continue;
                /* No lookahead gate at the stop row: every board that completes
                   it is emitted -- whether a row fits above is deliberately the
                   next stage's problem. Rank by the heuristic terms only. */
                float score = score_stop(t, e->row);
                pool_append(ctx, sc, t, e->parent_idx, score, &mv);
                e->quota--;
                ab_full = true;
            }
            /* Valid A+B but no completable C: keep the A+B partial if requested. */
            if (beam_partials() && !ab_full) emit_incomplete(ctx, p, &mv, e->row, ROWMASK_AB);
        }
        if (beam_partials()) emit_AC_partials(ctx, p, &mv, e->row, forbidA);
        return;
    }
    if (!cB) return;                    /* stop-row-only fall-through ends above */

    /* The dead start (dead_start_checked), hoisted out of the per-child gate.
       The next row's column-1 cell needs an unused inner piece with the left
       border's colour on its left and this A chain's first top as its bottom.
       Those candidates (2.7 on average) are known here, before any B or C: an
       A record with none free has no child that can start the next row, a B
       chain that takes the last one has none either, and each C chain then
       costs four bit clears. The children rejected are exactly score_child's;
       testing each scored candidate instead cost 8-9% of the beam's time. */
    uint64_t need1[4] = { 0, 0, 0, 0 };
    const int L1 = g_cur_left->right[e->row + 1], B1 = g_cat[ciA[0]].top;
    const bool ds_on = dead_start_checked(e->row) && color_is_inner(L1) && color_is_inner(B1);
    if (ds_on) {
        for (int k = 0; k < g_lb_count[L1][B1]; k++) {
            const uint16_t pid = LBSTEP_PID(g_lb_step[L1][B1][k]);
            if (!used_test(forbidA, pid)) used_set(need1, pid);
        }
        if (!(need1[0] | need1[1] | need1[2] | need1[3])) return;
    }

    /* Beam row, two regimes.

       BEAM AT CAPACITY -- up to B_TRY conflict-free B chains, and with
       --bc_window nB,nC (default 8,8) up to nB workable B chains x nC C
       completions are scored, of which the best is kept. The row's B and C
       segments -- 10 of its 14 pieces -- then stop being whatever the database's
       global, board-blind fan-out sort offered first, and the objective steers
       generation instead of merely filtering it. At 1,1 the first accepted child
       ends the search immediately; the B_TRY retry on a B chain whose C fails is
       orthogonal and unchanged.

       BEAM BELOW CAPACITY (e->keep_all) -- enumerate the B and C cells and keep
       every child, bounded by quota alone. Picking the best of a window is only
       worth anything while something is being discarded downstream, and
       select_beam discards nothing once the pool stops filling the row width.
       There the other candidates of the window are not losers, they are
       completions being thrown away at exactly the rows the search dies on. The
       finalizer's expansion has always worked this way, over sparse cells grown
       from a single locked board, which is the same regime a collapsing beam is
       in by row 10. Quota still bounds the total, so this buys depth per A
       record with breadth across A records rather than with more work. */
    const bool window = (g_bc_nB > 1 || g_bc_nC > 1) && !e->keep_all;
    const uint32_t nB_lim = e->keep_all ? cB->n : g_bc_nB;
    RowChoice best_mv; float best_score = 0.0f; uint64_t best_sig = 0;
    uint8_t best_flags = 0;
    bool have_best = false;
    /* The runner-up, for --bc_window_accept F < 1. Not on the backtracker's root
       row: its variety pays only while later beam rows still select, and every
       root goes straight to the exhaustive search. */
    RowChoice sec_mv = {0}; float sec_score = 0.0f; uint64_t sec_sig = 0;
    uint8_t sec_flags = 0;
    bool have_sec = false;
    const bool track_sec = window && g_bc_accept < 1.0
                        && !(g_backtrack_row && (uint32_t)e->row == g_backtrack_row);
    uint32_t nb_done = 0;
    /* The retry budget has to grow with the window, or the window cannot fill.
       b_left is spent on every conflict-free B chain, while nb_done counts only a
       B chain that PRODUCED a child -- so at nB = 3 the loop must find three
       productive B chains inside B_TRY conflict-free tries. Deep rows are
       conflict-dominated, so a fixed B_TRY starves any nB > 1 and the window
       would look ineffective for a reason unrelated to its merit. Exactly B_TRY
       at nB = 1, so the legacy path is untouched. */
    int b_left = B_TRY + (int)g_bc_nB - 1;
    /* --exhaust_inner_color with the bias on: the window takes its B chains in
       order of the marked faces they carry (stable, so ties keep the database
       order), from the first EXIN_LOOK conflict-free ones. Measured with
       E555_EXIN_PROBE (which turns this off to see the database order): a
       chain past the window carried more marked faces in about half of the
       window picks. */
    uint32_t ord[EXIN_LOOK];
    int nord = -1;
    if (window && g_exin_bias && g_exin_mark && !g_exin_probe) {
        int fz[EXIN_LOOK];
        nord = 0;
        for (uint32_t jb = 0; jb < cB->n && nord < EXIN_LOOK; jb++) {
            uint16_t ciB[CHAIN_LEN]; int la_C;
            if (!pick_segB(cB, jb, rt + 6, forbidA, ciB, la_B, &la_C)) continue;
            int f = 0;
            for (int i = 0; i < CHAIN_LEN; i++) f += exin_faces(&g_cat[ciB[i]]);
            int k = nord++;
            while (k > 0 && fz[k - 1] < f) { ord[k] = ord[k - 1]; fz[k] = fz[k - 1]; k--; }
            ord[k] = jb; fz[k] = f;
        }
    }
    const uint32_t nloop = nord >= 0 ? (uint32_t)nord : cB->n;
    for (uint32_t it = 0; it < nloop && nb_done < nB_lim && e->quota > 0; it++) {
        const uint32_t jb = nord >= 0 ? ord[it] : it;
        if (!e->keep_all && b_left <= 0) break;
        uint16_t ciB[CHAIN_LEN]; int la_C;
        if (!pick_segB(cB, jb, rt + 6, forbidA, ciB, la_B, &la_C)) continue;
        b_left--;
        if (!color_is_inner(la_C)) continue;
        const Cell *cC = g_db[INNER_IDX(la_C)][INNER_IDX(rt[11])][INNER_IDX(rt[12])]
                             [INNER_IDX(rt[13])][INNER_IDX(rt[14])][rt[15]];
        if (!cC) continue;
        uint64_t maskB[4]; mask_of_chain(ciB, CHAIN_LEN, maskB);
        const uint64_t need1B[4] = { need1[0] & ~maskB[0], need1[1] & ~maskB[1],
                                     need1[2] & ~maskB[2], need1[3] & ~maskB[3] };
        if (ds_on && !(need1B[0] | need1B[1] | need1B[2] | need1B[3])) continue;
        uint64_t forbidB[4] = { forbidA[0]|maskB[0], forbidA[1]|maskB[1],
                                forbidA[2]|maskB[2], forbidA[3]|maskB[3] };
        memcpy(&mv.ci[CHAIN_LEN], ciB, CHAIN_LEN * sizeof(uint16_t));  /* B is fixed here */
        uint32_t nc_done = 0;
        const uint32_t nC_lim = e->keep_all ? cC->n : g_bc_nC;
        /* The same ordering for the C chains (4 pieces; the right edge's inner
           face is the column-14 piece's right face, already counted). */
        uint32_t ordC[EXIN_LOOK];
        int nordC = -1;
        if (nord >= 0) {
            int fz[EXIN_LOOK];
            nordC = 0;
            for (uint32_t jc = 0; jc < cC->n && nordC < EXIN_LOOK; jc++) {
                uint16_t ciC[CHAIN_LEN-1]; uint8_t rterm;
                if (!pick_segC(cC, jc, rt + 11, forbidB, ciC, la_C, &rterm)) continue;
                int f = 0;
                for (int i = 0; i < CHAIN_LEN - 1; i++) f += exin_faces(&g_cat[ciC[i]]);
                int k = nordC++;
                while (k > 0 && fz[k - 1] < f) { ordC[k] = ordC[k - 1]; fz[k] = fz[k - 1]; k--; }
                ordC[k] = jc; fz[k] = f;
            }
        }
        const uint32_t ncloop = nordC >= 0 ? (uint32_t)nordC : cC->n;
        for (uint32_t itc = 0; itc < ncloop && nc_done < nC_lim && e->quota > 0; itc++) {
            const uint32_t jc = nordC >= 0 ? ordC[itc] : itc;
            uint16_t ciC[CHAIN_LEN-1]; uint8_t rterm;
            if (!pick_segC(cC, jc, rt + 11, forbidB, ciC, la_C, &rterm)) continue;
            memcpy(&mv.ci[2*CHAIN_LEN], ciC, (CHAIN_LEN-1) * sizeof(uint16_t));
            mv.rterm = rterm;
            if (ds_on) {                        /* does C take the last free column-1 piece? */
                uint64_t n1[4] = { need1B[0], need1B[1], need1B[2], need1B[3] };
                for (int i = 0; i < CHAIN_LEN - 1; i++) used_clear(n1, g_cat[ciC[i]].piece_id);
                if (!(n1[0] | n1[1] | n1[2] | n1[3])) continue;
            }
            /* Lookahead first: an exact one-row death costs nothing to find here,
               where it used to cost a board copy, commit_row and a parity scan. */
            uint32_t nA; uint64_t fB, fC;
            if (!child_lookahead(mv.ci, rterm, e->row, &nA, &fB, &fC)) continue;
            *t = *p; commit_row(t, e->row, &mv);
            if (!parity_ok(t)) continue;
            if (g_exhaust_inner && !exin_child_ok(t, e->row, sc))
                continue;
            float score = score_scanned(t, e->row, nA, fB, fC);
            if (e->keep_all) {                  /* starved beam: keep them all */
                pool_append(ctx, sc, t, e->parent_idx, score, &mv);
                e->quota--;
                nc_done++;
                continue;
            }
            if (!window) {                      /* legacy: first hit wins */
                pool_append(ctx, sc, t, e->parent_idx, score, &mv);
                e->quota--;
                return;
            }
            nc_done++;
            if (!have_best || score > best_score) {
                if (track_sec && have_best) {
                    sec_score = best_score; sec_mv = best_mv; sec_sig = best_sig;
                    sec_flags = best_flags; have_sec = true;
                }
                best_score = score; best_mv = mv; best_sig = frontier_sig(t);
                best_flags = t->flags;
                have_best = true;
            } else if (track_sec && (!have_sec || score > sec_score)) {
                sec_score = score; sec_mv = mv; sec_sig = frontier_sig(t);
                sec_flags = t->flags; have_sec = true;
            }
        }
        if (nc_done) nb_done++;                 /* a B chain that produced a child */
    }
    if (have_sec) {
        /* Keyed on the record, not drawn from e->rng: the choice is the same
           however the parent is sliced over threads, and the phase-2 stream is
           untouched. */
        RNG r = rng_for(e->cfg_hash ^ 0xACCE97ULL, (uint32_t)e->row, e->parent_idx, j);
        double u = (double)(rng_next(&r) >> 11) * (1.0 / 9007199254740992.0);
        if (u >= g_bc_accept) {
            best_score = sec_score; best_mv = sec_mv; best_sig = sec_sig;
            best_flags = sec_flags;
        }
    }
    if (have_best) {
        pool_append_sig(ctx, sc, best_sig, e->parent_idx, best_score, &best_mv, best_flags);
        e->quota--;
        if (g_exin_probe && g_exin_mark && window) {
            /* E555_EXIN_PROBE: past the B chains the window looked at (and the
               nC first C chains under the kept B), does a conflict-free one
               carry more marked faces than the kept child's? */
            int fb = 0, fc = 0;
            for (int i = CHAIN_LEN; i < 2 * CHAIN_LEN; i++) fb += exin_faces(&g_cat[best_mv.ci[i]]);
            for (int i = 2 * CHAIN_LEN; i < EDGE_LEN; i++) fc += exin_faces(&g_cat[best_mv.ci[i]]);
            const int seen_b = B_TRY + (int)g_bc_nB - 1 - b_left;
            bool more_b = false, more_c = false;
            int nf = 0, look = 0;
            for (uint32_t jb = 0; jb < cB->n && look < 16 && !more_b; jb++) {
                uint16_t ciB[CHAIN_LEN]; int la_C;
                if (!pick_segB(cB, jb, rt + 6, forbidA, ciB, la_B, &la_C)) continue;
                if (nf++ < seen_b) continue;
                look++;
                int f = 0;
                for (int i = 0; i < CHAIN_LEN; i++) f += exin_faces(&g_cat[ciB[i]]);
                more_b = f > fb;
            }
            uint64_t maskB[4]; mask_of_chain(&best_mv.ci[CHAIN_LEN], CHAIN_LEN, maskB);
            uint64_t forbidB[4] = { forbidA[0]|maskB[0], forbidA[1]|maskB[1],
                                    forbidA[2]|maskB[2], forbidA[3]|maskB[3] };
            const int la_C = g_cat[best_mv.ci[2 * CHAIN_LEN - 1]].right;
            const Cell *cC = color_is_inner(la_C) ? g_db[INNER_IDX(la_C)][INNER_IDX(rt[11])][INNER_IDX(rt[12])]
                                                        [INNER_IDX(rt[13])][INNER_IDX(rt[14])][rt[15]] : NULL;
            nf = 0; look = 0;
            for (uint32_t jc = 0; cC && jc < cC->n && look < 16 && !more_c; jc++) {
                uint16_t ciC[CHAIN_LEN-1]; uint8_t rterm;
                if (!pick_segC(cC, jc, rt + 11, forbidB, ciC, la_C, &rterm)) continue;
                if (nf++ < (int)g_bc_nC) continue;
                look++;
                int f = 0;
                for (int i = 0; i < CHAIN_LEN - 1; i++) f += exin_faces(&g_cat[ciC[i]]);
                more_c = f > fc;
            }
            #pragma omp atomic
            g_exin.probe_A++;
            if (more_b) {
                #pragma omp atomic
                g_exin.probe_B++;
            }
            if (more_c) {
                #pragma omp atomic
                g_exin.probe_C++;
            }
        }
    }
}

static uint32_t gcd_u32(uint32_t a, uint32_t b) {
    while (b) { uint32_t t = a % b; a = b; b = t; }
    return a;
}

/* Set after each row's selection: did every deduplicated candidate survive?
   Read by the NEXT row's expansion -- see keep_all in expand_row. */
static bool g_beam_unpruned = false;

static void expand_row(BeamCtx *ctx, const BeamEntry *beam, uint32_t beam_n,
                       int row, uint64_t cfg_hash, Scratch **scratch) {
    ctx->pool_n = 0;
    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();

    uint32_t n_slices = 1;
    if (beam_n < 8u*(uint32_t)nt) {
        n_slices = (8u*(uint32_t)nt) / beam_n;
        if (n_slices == 0) n_slices = 1;
        if (n_slices > 1024u) n_slices = 1024u;
    }
    uint64_t pool_target = (uint64_t)g_pool_factor * g_beam_width;
    uint32_t quota_parent = (uint32_t)(pool_target / beam_n);
    /* At least 8 children per parent (the pool target uses the base width, so
       the floor is what keeps the expanded rows' pool at 8 per board), but
       never more than --pool_factor asks: --pool_factor 1 keeps 1. */
    const uint32_t quota_floor = g_pool_factor < 8 ? g_pool_factor : 8;
    if (quota_parent < quota_floor) quota_parent = quota_floor;
    uint64_t budget_parent = (uint64_t)quota_parent * SCAN_FACTOR;
    if (budget_parent < MIN_DECODE_BUDGET) budget_parent = MIN_DECODE_BUDGET;
    /* Slicing is a pure parallel decomposition: both scan phases below are
       strided by n_slices and the quota/budget are divided by it, so a parent is
       given the same total effort however many slices it is cut into -- and so
       however many threads the run has. Capping the slice count by the quota
       keeps the two floors just below from rounding that total up. */
    if (n_slices > quota_parent) n_slices = quota_parent;
    uint32_t quota_slice = quota_parent / n_slices; if (quota_slice == 0) quota_slice = 1;
    uint64_t budget_slice = budget_parent / n_slices; if (budget_slice < 64) budget_slice = 64;
    const bool at_stop = row_is_stop((uint32_t)row);
    /* Did the PREVIOUS row keep everything it generated? Then selection is not
       discarding anything -- select_beam early-returns on kept <= K -- and this
       row is very likely in the same regime. There, keeping one child per
       segment-A record throws away completions for no gain, so try_A keeps them
       all instead: exactly what the finalizer's expansion already does, and for
       the same reason.

       This is the previous row's MEASURED outcome, not a prediction from the
       beam width. `beam_n < beam_eff_K(row)` looks like the same test and is
       not: at row 1 a single parent branches wide enough to overfill any beam,
       so the width comparison says "starved" while the pool prunes 400:1. The
       measurement cannot make that mistake, and it starts false, so row 1 keeps
       the one-child economy.

       It cannot inflate the pool either: e->quota still falls once per accepted
       child and quota_parent is pool_target/beam_n, so the total is bounded by
       pool_factor x beam_width either way. keep_all REALLOCATES that quota from
       breadth across A records to depth within one. Where the beam is full that
       trade would cost A-diversity, which is why it is off there. */
    const bool keep_all = g_beam_unpruned;
    /* Does any enabled orientation place a clue on this row? */
    bool clue_row = false;
    if (g_clue_mask) {
        int pi_[3], pk_[3]; uint16_t pv_[3];
        for (int o = 0; o < 4 && !clue_row; o++)
            if ((g_clue_orients & (1u << o)) && clue_pins_for(row, o, pi_, pk_, pv_)) clue_row = true;
    }

    uint64_t items = (uint64_t)beam_n * n_slices;
    #pragma omp parallel for schedule(dynamic, 8) num_threads(nt)
    for (uint64_t it = 0; it < items; it++) {
        if (g_stop) continue;
        uint32_t pi = (uint32_t)(it / n_slices);
        uint32_t sl = (uint32_t)(it % n_slices);
        Scratch *sc = scratch[omp_get_thread_num()];
        /* Before expand_prepare, whose guard would drop this parent when its
           segment-A cell is empty -- exactly the case a B+C partial records.
           Once per parent, not once per slice. */
        if (at_stop && beam_partials() && sl == 0 && !clue_row)
            try_BC(ctx, &beam[pi], row);
        if (clue_row) {
            /* A clue row is expanded ONCE per parent, not once per slice: the
               pinned walk already enumerates the parent's whole candidate set.
               Letting the other slices fall through would run the ordinary
               unclued expansion beside it and quietly fill the row with boards
               that ignore the clue. */
            if (sl != 0) continue;
            if (!expand_clue_row(ctx, &beam[pi], pi, row, at_stop, sc,
                                 quota_parent, budget_parent))
                continue;                  /* this parent owes a clue it just placed */
        }
        Expand e;
        if (!expand_prepare(&e, &beam[pi], pi, row, at_stop)) continue;
        /* Seeded per parent, not per slice. That used to be load-bearing: the
           slices shared ONE cycle over the whole cell and had to agree on it to
           divide it. Phase 2 now permutes only the slice's own untouched tail,
           so the shared key merely keeps a parent's randomness a function of the
           parent and the row rather than of where its work landed. */
        e.rng = rng_for(cfg_hash, (uint32_t)row, pi, 0xFFFFFFFFu);
        e.quota = quota_slice; e.budget = budget_slice;
        e.keep_all = keep_all;
        e.cfg_hash = cfg_hash;

        /* Phase 1: this slice's stride of the cell in promise order (the cell is
           fan-out sorted, so the prefix holds the most continuable chains),
           reserving a quarter of the budget for the randomized phase. */
        const uint64_t rand_budget = budget_slice / 4;
        const uint32_t n = e.cA->n;
        /* Slice sl owns the slice-local indices m = 0..n_sl-1, which are the
           global records sl, sl+n_slices, ... Phase 1 walks them in order; m_done
           records how far it got, so phase 2 can take the rest and ONLY the
           rest. */
        const uint32_t n_sl = (sl < n) ? ((n - sl + n_slices - 1) / n_slices) : 0;
        uint32_t m_done = 0;
        /* --exhaust_inner_color with the bias on: the first 4 x quota records
           of the slice are tried in order of their marked faces, so the
           parent's quota goes to the colour's chains first; the rest of
           phase 1 and phase 2 continue past that look-ahead as usual. */
        if (g_exin_bias && g_exin_mark && !g_exin_probe && !keep_all) {
            uint32_t L = 4u * quota_slice;
            if (L > n_sl) L = n_sl;
            if (L > EXIN_A_LOOK_MAX) L = EXIN_A_LOOK_MAX;
            const uint32_t no = exin_order_A(&e, sl, n_slices, L, sc->a_ord);
            for (uint32_t k = 0; k < no; k++) {
                if (e.quota == 0 || e.budget <= rand_budget) break;
                try_A(&e, ctx, sl + (uint32_t)sc->a_ord[k] * n_slices, sc);
            }
            m_done = L;
        }
        for (; m_done < n_sl; m_done++) {
            if (e.quota == 0 || e.budget <= rand_budget) break;
            try_A(&e, ctx, sl + m_done * n_slices, sc);
        }
        /* Phase 2: the records phase 1 did not reach, in one random full-cycle
           permutation (random start + stride coprime to the length visits every
           position exactly once).

           Phase 1 covers a PREFIX of the slice in the cell's fan-out order, so
           the tail is what is left to sample -- and permuting only the tail is
           what makes the two phases disjoint. Permuting the whole cell instead,
           as this did before, re-walked everything phase 1 had just done
           whenever quota was not the binding constraint; try_A is deterministic
           in its record, so every one of those was a bit-identical duplicate
           child. That is not a rare corner: quota only binds while the beam is
           full, so the waste was exactly 2x at the early rows AND at the
           collapsing rows 9-12, and near zero in between. Measured before this
           change, candidates/unique sat at 2.0000 for every row with quota
           headroom.

           When phase 1 exhausted the slice, L is 0 and phase 2 correctly does
           nothing. */
        const uint32_t L = n_sl - m_done;
        if (e.quota > 0 && e.budget > 0 && L > 1) {
            uint32_t start = rng_uniform(&e.rng, L);
            uint32_t step = 1;
            if (L > 2) { do step = 1 + rng_uniform(&e.rng, L - 1); while (gcd_u32(step, L) != 1); }
            uint32_t pos = start;
            for (uint32_t k = 0; k < L && e.quota > 0 && e.budget > 0; k++) {
                try_A(&e, ctx, sl + (m_done + pos) * n_slices, sc);
                pos += step; if (pos >= L) pos -= L;
            }
        } else if (e.quota > 0 && e.budget > 0 && L == 1) {
            try_A(&e, ctx, sl + m_done * n_slices, sc);
        }
        pool_flush(ctx, sc);
    }
    /* Every `continue` above skips the in-loop flush, so a thread whose LAST
       work item took one leaves children sitting in its buffer. They would then
       be flushed into the NEXT row's pool, where their parent indices point into
       the wrong beam -- boards that fail parity on rebuild. Drain every buffer
       here so no child can outlive the row that made it. */
    for (int t = 0; t < nt; t++) pool_flush(ctx, scratch[t]);
    if (g_exhaust_inner && row >= 0 && row <= PUZZLE_SIDE)
        for (int t = 0; t < nt; t++) {
            Scratch *sc = scratch[t];
            g_exin.ck_checked[row] += sc->exin_checked; sc->exin_checked = 0;
            for (int k = 0; k < EXIN_CUTS; k++) { g_exin.ck_cut[k][row] += sc->exin_cut[k]; sc->exin_cut[k] = 0; }
            for (int k = 0; k < EXIN_HB; k++) {
                g_exin.hl[row][k] += sc->exin_hl[k]; g_exin.hr[row][k] += sc->exin_hr[k];
                sc->exin_hl[k] = sc->exin_hr[k] = 0;
            }
        }
    maha_close_row(row);        /* this row's spread calibrates the next one */
    corner_close_row(row);      /* likewise u_row, under --lambda_corners */
}

/* -- Beam selection --------------------------------------------------------- */

/* A pool entry's place in the pool is the order the threads flushed their
   buffers, which depends on timing, so it cannot break a tie. The child's
   content can: its parent, then its row. Two children of one signature always
   tie (their scores are a function of the frontier), and at --pool_factor 64
   that is common, so this is what makes a seeded run repeat. */
static const PoolEntry *g_rank_pool = NULL;
static inline int pool_entry_cmp(uint32_t a, uint32_t b) {
    const PoolEntry *x = &g_rank_pool[a], *y = &g_rank_pool[b];
    if (x->parent != y->parent) return x->parent < y->parent ? -1 : 1;
    const int c = memcmp(x->mv.ci, y->mv.ci, sizeof x->mv.ci);
    if (c) return c;
    if (x->mv.rterm != y->mv.rterm) return x->mv.rterm < y->mv.rterm ? -1 : 1;
    if (x->flags != y->flags) return x->flags < y->flags ? -1 : 1;
    return (a > b) - (a < b);
}

static int cmp_sortrec_desc(const void *a, const void *b) {
    const SortRec *x = a, *y = b;
    if (x->score != y->score) return (x->score < y->score) ? 1 : -1;
    return pool_entry_cmp(x->idx, y->idx);
}

/* Sort n SortRecs descending by score: parallel chunk qsorts + one k-way merge. */
static void sort_recs_desc(SortRec *a, SortRec *tmp, uint32_t n, int nt) {
    if (n < (1u << 17) || nt <= 1) { qsort(a, n, sizeof(SortRec), cmp_sortrec_desc); return; }
    if (nt > 64) nt = 64;
    uint32_t bnd[65];
    for (int t = 0; t <= nt; t++) bnd[t] = (uint32_t)((uint64_t)n * t / nt);
    #pragma omp parallel for schedule(static, 1) num_threads(nt)
    for (int t = 0; t < nt; t++)
        qsort(a + bnd[t], bnd[t+1] - bnd[t], sizeof(SortRec), cmp_sortrec_desc);
    uint32_t head[64];
    for (int t = 0; t < nt; t++) head[t] = bnd[t];
    for (uint32_t o = 0; o < n; o++) {
        int best = -1;
        for (int t = 0; t < nt; t++) {
            if (head[t] == bnd[t+1]) continue;
            if (best < 0 || cmp_sortrec_desc(&a[head[t]], &a[head[best]]) < 0) best = t;
        }
        tmp[o] = a[head[best]++];
    }
    memcpy(a, tmp, (size_t)n * sizeof(SortRec));
}

/* Deduplicate the pool by frontier signature, keeping the BEST score per
   signature (two boards with the same used-set and exposed tops have identical
   futures, so only the top-scored representative needs to survive). The hash
   table is region-sharded:
   every signature belongs to exactly one thread's slot range, so threads insert
   without locks; probing wraps within the owner's range. Fills ctx->keep[]
   with the survivors' pool indices, best score first; returns the count. */
static int g_dedup_drop_warned = 0;

static uint32_t dedup_and_rank(BeamCtx *ctx, uint64_t pool_n, int nt) {
    /* Size the table to the pool actually in hand, not to the worst case the
       arena was reserved for. ctx->sig_sz is next_pow2(2*pool_cap) -- 33.5 M
       slots at default settings -- so using all of it every row costs a 268 MB
       memset and a 33.5 M-slot scan whether the row produced eleven million
       candidates or forty. On a locked board the small case IS the normal
       regime: a measured finalizer run spent 248.9s in here while its per-row
       pools held 31..1389 boards. Powers of two only (the probe masks), at
       least 64 slots per thread so every shard has room to probe, and never
       more than was allocated. Only the touched prefix of the arena ever faults
       in, so this lowers resident memory as well. */
    g_rank_pool = ctx->pool;
    size_t sz = 4;
    while (sz < ctx->sig_sz && (uint64_t)sz < pool_n * 2) sz *= 2;
    while (sz < ctx->sig_sz && sz < (size_t)nt * 64)      sz *= 2;
    const size_t mask = sz - 1;
    memset(ctx->sig_key, 0, sz * sizeof(uint64_t));

    uint64_t dropped = 0;
    #pragma omp parallel num_threads(nt) reduction(+:dropped)
    {
        int t = omp_get_thread_num();
        int T = omp_get_num_threads();
        size_t lo = sz * (size_t)t / T, hi = sz * (size_t)(t+1) / T;
        if (hi > lo) {
            for (uint64_t i = 0; i < pool_n; i++) {
                uint64_t s = ctx->pool[i].sig;
                size_t h = (size_t)s & mask;
                if (h < lo || h >= hi) continue;
                float sc = ctx->pool[i].score;
                size_t probes = hi - lo;
                for (;;) {
                    if (probes-- == 0) { dropped++; break; }   /* shard full */
                    if (ctx->sig_key[h] == 0) {
                        ctx->sig_key[h] = s; ctx->sig_score[h] = sc; ctx->sig_idx[h] = (uint32_t)i;
                        break;
                    }
                    if (ctx->sig_key[h] == s) {
                        /* The child's content breaks a score tie (see
                           pool_entry_cmp), so which of two equally scored boards
                           represents the signature depends neither on the order
                           its shard saw them nor on where they landed in the pool. */
                        if (sc > ctx->sig_score[h] ||
                            (sc == ctx->sig_score[h] && pool_entry_cmp((uint32_t)i, ctx->sig_idx[h]) < 0)) {
                            ctx->sig_score[h] = sc; ctx->sig_idx[h] = (uint32_t)i;
                        }
                        break;
                    }
                    h++; if (h == hi) h = lo;
                }
            }
        }
    }
    if (dropped && !g_dedup_drop_warned) {
        g_dedup_drop_warned = 1;
        fprintf(stderr, "[warn] dedup: %llu candidate(s) dropped, a signature shard "
                        "filled up (table %zu slots, pool %llu)\n",
                (unsigned long long)dropped, sz, (unsigned long long)pool_n);
    }

    uint32_t kept = 0;
    for (size_t h = 0; h < sz; h++) {
        if (!ctx->sig_key[h]) continue;
        ctx->srt[kept].score = ctx->sig_score[h];
        ctx->srt[kept].idx   = ctx->sig_idx[h];
        kept++;
    }
    sort_recs_desc(ctx->srt, ctx->srt_tmp, kept, nt);
    for (uint32_t i = 0; i < kept; i++) ctx->keep[i] = ctx->srt[i].idx;
    return kept;
}

/* The backtrack row's candidates bypass FRONTIER deduplication: each is the
   root of an exhaustive search, and two roots sharing a frontier reach the
   same upper rows under different lower ones -- distinct boards, both wanted.
   The raw pool is score-sorted and becomes ctx->keep, the roots' order. */
static uint32_t rank_pool_raw(BeamCtx *ctx, uint64_t pool_n, int nt) {
    if (pool_n > UINT32_MAX) fatal("stop-row pool exceeds 32-bit ranking index");
    uint32_t n = (uint32_t)pool_n;
    g_rank_pool = ctx->pool;
    #pragma omp parallel for schedule(static) num_threads(nt)
    for (uint32_t i = 0; i < n; i++) {
        ctx->srt[i].score = ctx->pool[i].score;
        ctx->srt[i].idx = i;
    }
    sort_recs_desc(ctx->srt, ctx->srt_tmp, n, nt);
    for (uint32_t i = 0; i < n; i++) ctx->keep[i] = ctx->srt[i].idx;
    return n;
}

/* Prune the ranked survivors to target_K: a score band (respecting the
   per-parent offspring cap) plus a random band of frac_rand_now * target_K,
   then best-first fill of any remainder. */
static uint32_t select_beam(BeamCtx *ctx, uint32_t kept, uint32_t beam_n,
                            uint32_t target_K, uint32_t cap, double frac_rand_now,
                            RNG *rng) {
    const uint32_t K = target_K;
    if (kept <= K) { for (uint32_t i = 0; i < kept; i++) ctx->sel[i] = i; return kept; }
    memset(ctx->taken, 0, kept);
    memset(ctx->offspring, 0, (size_t)beam_n*sizeof(uint32_t));
    uint32_t n_sel = 0, got = 0;

    /* Per-orientation floor. Each orientation is a different hypothesis about
       which puzzle side is our row 0, and the score cannot compare them -- left
       to pure merit one orientation crowds the rest out and the search silently
       stops being complete. So each gets a guaranteed min(n_o, K/8) taken in its
       own score order, and whatever a thin orientation cannot fill simply stays
       unclaimed: the passes below run unchanged over the same taken[] array and
       spend the remainder on merit. Clues off leaves n_sel at 0 and every count
       below identical to what it was before this existed. */
    if (g_clue_mask) {
        const uint32_t floor_o = (uint32_t)(CLUE_FLOOR_FRAC * (double)K / 4.0);
        for (int o = 0; o < 4 && floor_o; o++) {
            uint32_t got_o = 0;
            for (uint32_t i = 0; i < kept && got_o < floor_o; i++) {
                if (ctx->taken[i]) continue;
                const PoolEntry *pe = &ctx->pool[ctx->keep[i]];
                if (!(pe->flags & FLAG_ORIENT_SET)) continue;
                if ((pe->flags & FLAG_ORIENT_MASK) != (uint8_t)o) continue;
                if (cap && ctx->offspring[pe->parent] >= cap) continue;
                ctx->offspring[pe->parent]++;
                ctx->taken[i] = 1; ctx->sel[n_sel++] = i; got_o++;
            }
        }
    }

    /* Split what is left the way the whole beam was split before. */
    const uint32_t rem = (n_sel < K) ? K - n_sel : 0;
    uint32_t k_rand = (uint32_t)(frac_rand_now * rem);
    if (k_rand > rem) k_rand = rem;
    uint32_t k_top = rem - k_rand;
    for (uint32_t i = 0; i < kept && got < k_top; i++) {
        if (ctx->taken[i]) continue;                  /* the orientation floor has it */
        uint32_t par = ctx->pool[ctx->keep[i]].parent;
        if (cap && ctx->offspring[par] >= cap) continue;
        ctx->offspring[par]++; ctx->taken[i] = 1; ctx->sel[n_sel++] = i; got++;
    }
    got = 0;
    uint64_t draws = (uint64_t)k_rand*32 + 1024;
    while (got < k_rand && draws-- > 0) {
        uint32_t i = rng_uniform(rng, kept);
        if (ctx->taken[i]) continue;
        ctx->taken[i] = 1; ctx->sel[n_sel++] = i; got++;
    }
    for (uint32_t i = 0; i < kept && n_sel < K; i++) {
        if (ctx->taken[i]) continue;
        ctx->taken[i] = 1; ctx->sel[n_sel++] = i;
    }
    return n_sel;
}

static int cmp_u32_asc(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* --backtrack_row_factor M > 0: the backtrack row's deduplicated, ranked
   candidates are cut to M x the row's width by the beam's own selection (same
   per-parent cap, random band and selection seed as a beam row), and the
   survivors are left in ctx->keep[0..n), still in rank order, as the roots. */
static uint32_t select_roots(BeamCtx *ctx, uint32_t kept, uint32_t beam_n, int row,
                             uint64_t cfg_hash) {
    uint64_t target = (uint64_t)g_bt_factor * beam_eff_K(row);
    if (target >= kept) return kept;
    RNG sel_rng = rng_for(cfg_hash, (uint32_t)row, 0xFFFFFFFFu, 1u);
    uint32_t n = select_beam(ctx, kept, beam_n, (uint32_t)target,
                             parent_cap_eff(row), g_frac_rand, &sel_rng);
    qsort(ctx->sel, n, sizeof *ctx->sel, cmp_u32_asc);
    /* In place, so it needs sel[i] >= i, i.e. no index twice: one repeat would
       make the entries after it copies of a few roots. */
    for (uint32_t i = 0; i < n; i++) {
        if (i && ctx->sel[i] <= ctx->sel[i - 1]) fatal("internal error: a root was selected twice");
        ctx->keep[i] = ctx->keep[ctx->sel[i]];
    }
    return n;
}

/* --backtrack_unlock_right (unlock row U <= N): candidates that differed only
   in the columns their rows U..N give back are now the same board, and would repeat the same search. The
   first of each, in rank order, stays in ctx->keep[0..kept) (compacted in
   place); the count left is returned and the repeats go to *repeats. The
   fingerprints are computed in parallel and inserted serially in rank order,
   so which candidate survives cannot depend on the thread count; a matching
   fingerprint is confirmed cell by cell. ctx->sig_key/sig_idx are free here:
   the next dedup_and_rank clears them before use. */
static uint64_t *g_root_fp = NULL;
static uint32_t  g_root_fp_cap = 0;

static void root_rows(const BeamCtx *ctx, const BeamEntry *beam, uint32_t pi, int N,
                      RowChoice rows[EDGE_LEN]) {
    const PoolEntry *pe = &ctx->pool[pi];
    collect_rows(ctx, &beam[pe->parent], rows);
    rows[N] = pe->mv;
}

static bool root_same(const BeamCtx *ctx, const BeamEntry *beam, uint32_t a, uint32_t b, int N) {
    if (ctx->pool[a].flags != ctx->pool[b].flags) return false;
    RowChoice ra[EDGE_LEN], rb[EDGE_LEN];
    root_rows(ctx, beam, a, N, ra);
    root_rows(ctx, beam, b, N, rb);
    for (int r = 1; r <= N; r++) {
        if (memcmp(ra[r].ci, rb[r].ci, (size_t)last_inner(r) * sizeof ra[r].ci[0])) return false;
        if (!unlock_narrow(r) && ra[r].rterm != rb[r].rterm) return false;
    }
    return true;
}

static uint32_t unique_roots(BeamCtx *ctx, const BeamEntry *beam, uint32_t kept, int N,
                             int nt, uint64_t *repeats) {
    if (g_root_fp_cap < kept) {
        g_root_fp = xrealloc(g_root_fp, (size_t)kept * sizeof *g_root_fp);
        g_root_fp_cap = kept;
    }
    #pragma omp parallel for schedule(static) num_threads(nt)
    for (uint32_t i = 0; i < kept; i++) {
        const uint32_t pi = ctx->keep[i];
        RowChoice rows[EDGE_LEN];
        root_rows(ctx, beam, pi, N, rows);
        uint64_t fp = 14695981039346656037ULL ^ ctx->pool[pi].flags;
        for (int r = 1; r <= N; r++) {
            for (int c = 0; c < last_inner(r); c++) { fp ^= rows[r].ci[c]; fp *= 1099511628211ULL; }
            if (!unlock_narrow(r)) { fp ^= rows[r].rterm; fp *= 1099511628211ULL; }
        }
        g_root_fp[i] = fp ? fp : 1;
    }
    size_t sz = 4;
    while (sz < ctx->sig_sz && (uint64_t)sz < (uint64_t)kept * 2) sz *= 2;
    const size_t mask = sz - 1;
    memset(ctx->sig_key, 0, sz * sizeof *ctx->sig_key);
    uint32_t n = 0;
    for (uint32_t i = 0; i < kept; i++) {
        const uint64_t fp = g_root_fp[i];
        const uint32_t pi = ctx->keep[i];
        size_t h = (size_t)splitmix64(fp) & mask;
        bool repeat = false;
        for (; ctx->sig_key[h]; h = (h + 1) & mask)
            if (ctx->sig_key[h] == fp && root_same(ctx, beam, ctx->sig_idx[h], pi, N)) { repeat = true; break; }
        if (repeat) continue;
        ctx->sig_key[h] = fp; ctx->sig_idx[h] = pi;
        ctx->keep[n++] = pi;
    }
    *repeats = kept - n;
    return n;
}

static void materialize_beam(BeamCtx *ctx, const BeamEntry *src, BeamEntry *dst,
                             uint32_t n_sel, int row) {
    if (ctx->log_cap[row] < n_sel) {
        ctx->log[row] = xrealloc(ctx->log[row], (size_t)n_sel * sizeof(RowLog));
        ctx->log_cap[row] = n_sel;
    }
    ctx->log_n[row] = n_sel;
    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    /* Static, not dynamic-64: the per-board work here is uniform, and a chunk of
       64 leaves a beam of a few hundred with fewer chunks than threads. */
    #pragma omp parallel for schedule(static) num_threads(nt)
    for (uint32_t i = 0; i < n_sel; i++) {
        const PoolEntry *pe = &ctx->pool[ctx->keep[ctx->sel[i]]];
        BeamEntry *d = &dst[i];
        *d = src[pe->parent];
        ctx->log[row][i].parent_log = d->log_idx;   /* parent's own log entry */
        ctx->log[row][i].mv = pe->mv;
        commit_row(d, row, &pe->mv);
        d->depth = (uint16_t)row; d->score = pe->score; d->log_idx = i;
        d->flags = pe->flags;
        assert(parity_ok(d));
    }
}

/* A stop-row board is prepared in one of two forms. Written as always, it is
   the formatted line tail; under --end_dive it is queued for the dives instead,
   as the board itself -- per cell, a piece (DV_EMPTY = open) and a rotation --
   so nothing is formatted only to be parsed back. Either form fits one
   EMIT_LINE_MAX slot; the preparation is parallel, emit_board_line serial. */
#define DIVE_SLOT_BYTES (NUM_PIECES * (sizeof(uint16_t) + 1))
_Static_assert(DIVE_SLOT_BYTES <= EMIT_LINE_MAX, "dive slot fits an emission slot");

/* Written boards by matched edges, for the summary's score line when nothing
   is dived (under --end_dive the dive engine keeps that tally). */
static uint64_t g_score_hist[DV_EDGES + 1];
/* Extension cells above the stop row (--cap_top cells excluded) of every
   written board, or of every dived one under --end_dive. */
static uint64_t g_ext_hist[PUZZLE_SIDE * PUZZLE_SIDE + 1];

/* Where the summary's best boards are: each output CSV this run appended to,
   and the data row (0-based, comments not counted -- the index
   tools/E555_viewer.py --row takes) the next written board lands on. The
   files are opened for append, so the rows earlier runs left are counted at
   open. */
static char   **g_out_files = NULL;
static int      g_out_file_n = 0, g_out_file_cur = -1;
static uint64_t g_file_rows = 0;

/* Data rows already in a board CSV: lines not starting with '#' or '%' that
   hold at least 512 fields, as the viewer counts them. */
static uint64_t count_board_rows(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    static char buf[1 << 20];
    uint64_t rows = 0;
    size_t commas = 0;
    bool at_start = true, comment = false;
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        for (size_t i = 0; i < n; i++) {
            const char ch = buf[i];
            if (at_start) { comment = ch == '#' || ch == '%'; at_start = false; }
            if (ch == ',') commas++;
            else if (ch == '\n') {
                if (!comment && commas >= 2 * NUM_PIECES - 1) rows++;
                commas = 0; at_start = true;
            }
        }
    if (!at_start && !comment && commas >= 2 * NUM_PIECES - 1) rows++;
    fclose(f);
    return rows;
}

/* Open a completions CSV for append and make it the file new rows are
   credited to. */
static FILE *open_completions(const char *path) {
    FILE *fp = fopen(path, "a");
    if (!fp) fatal("cannot open %s: %s", path, strerror(errno));
    setvbuf(fp, NULL, _IOFBF, EMIT_FILE_BUF);
    g_file_rows = (fseek(fp, 0, SEEK_END) == 0 && ftell(fp) > 0) ? count_board_rows(path) : 0;
    g_out_files = xrealloc(g_out_files, (size_t)(g_out_file_n + 1) * sizeof *g_out_files);
    g_out_files[g_out_file_n] = xmalloc(strlen(path) + 1);
    strcpy(g_out_files[g_out_file_n], path);
    g_out_file_cur = g_out_file_n++;
    return fp;
}

/* The five best values seen, each with the file and row it was written to;
   ties keep the earliest. */
#define TOP_KEEP 5
typedef struct { int v, file; uint64_t row; } TopRec;
typedef struct { int n; TopRec r[TOP_KEEP]; } TopList;
static TopList g_top_score, g_top_ext;
static void top_add(TopList *t, int v, uint64_t row) {
    if (t->n == TOP_KEEP && v <= t->r[TOP_KEEP - 1].v) return;
    int i = t->n < TOP_KEEP ? t->n++ : TOP_KEEP - 1;
    while (i > 0 && t->r[i - 1].v < v) { t->r[i] = t->r[i - 1]; i--; }
    t->r[i] = (TopRec){ v, g_out_file_cur, row };
}

/* --end_dive: dv_flush writes the rows; it reports each one's score here. */
static void dive_row_written(int score) { top_add(&g_top_score, score, g_file_rows++); }

/* A whole board as per-piece position/rotation vectors, into an emission
   slot: the text tail, or under --end_dive / --solid the dive engine's cell form. */
static int prepare_slot(const uint32_t pos[NUM_PIECES], const uint32_t rot[NUM_PIECES],
                        char *slot, uint16_t *score) {
    *score = 0;
    if (!dive_form()) {
        *score = (uint16_t)board_score(pos, rot);
        char *p = slot;
        for (int i = 0; i < NUM_PIECES; i++) { *p++ = ','; *p++ = ' '; p = u32a(p, pos[i]); }
        for (int i = 0; i < NUM_PIECES; i++) { *p++ = ','; *p++ = ' '; p = u32a(p, rot[i]); }
        *p++ = '\n';
        return (int)(p - slot);
    }
    uint16_t pid[NUM_PIECES];
    uint8_t *cr = (uint8_t *)slot + NUM_PIECES * sizeof(uint16_t);
    for (int x = 0; x < NUM_PIECES; x++) { pid[x] = DV_EMPTY; cr[x] = 0; }
    for (int p = 0; p < NUM_PIECES; p++)
        if (pos[p] < NUM_PIECES) { pid[pos[p]] = (uint16_t)p; cr[pos[p]] = (uint8_t)rot[p]; }
    memcpy(slot, pid, sizeof pid);
    return (int)DIVE_SLOT_BYTES;
}

static int prepare_board(const RowChoice rows[EDGE_LEN], int row, int orient,
                         const Ext *ext, char *slot, uint16_t *score) {
    uint32_t pos[NUM_PIECES], rot[NUM_PIECES];
    board_arrays(rows, row, ROWMASK_FULL, orient, ext, pos, rot);
    return prepare_slot(pos, rot, slot, score);
}

/* Write one board, or queue it for the dives; returns the data row it was
   written to (UINT64_MAX when queued). */
static void mt_push(const char *slot);
static uint64_t emit_board_line(const char *slot, size_t len) {
    if (dive_form()) {
        if (g_solid && !solid_room()) return UINT64_MAX;
        if (g_mt_T < 100) { mt_push(slot); g_solid_queued++; return UINT64_MAX; }
        uint16_t pid[NUM_PIECES];
        memcpy(pid, slot, sizeof pid);
        dv_add(pid, (const uint8_t *)slot + sizeof pid);
        g_solid_queued += g_solid > 0;
        return UINT64_MAX;
    }
    fprintf(g_completions_fp, "%s, %" PRIu64, g_board_id_str, g_solution_idx++);
    fwrite(slot, 1, len, g_completions_fp);
    return g_file_rows++;
}

/* Stop-row emission buffers, allocated on first use (emission is entered from
   serial code). One tile is ~12.6 MB. */
#define EMIT_TILE 4096
static char *g_emit_lines = NULL;    /* EMIT_TILE x EMIT_LINE_MAX */
static uint64_t *g_emit_fps = NULL;
static int  *g_emit_lens  = NULL;
static uint8_t *g_emit_corner = NULL;   /* --lambda_corners: corner_emit_code */
static uint8_t *g_emit_rsv    = NULL;   /* TOP reserve pieces left free */
static uint16_t *g_emit_sc    = NULL;   /* matched edges (no --end_dive) */

/* Emit the stop-row boards, best-scored first. Reconstructing a board, hashing
   it and converting its 512 fields is ~all of the cost and touches only
   read-only state, so a tile of boards is built in parallel; the dedup, the
   index draw and the write itself then run serially over that tile in rank
   order, so the file is byte for byte what emitting one board at a time
   produced. Boards losing the dedup were formatted for nothing -- parallel work
   traded against serial work, which is the point. */
static void emit_stop_row(BeamCtx *ctx, const BeamEntry *beam, uint32_t kept, int row) {
    if (!g_completions_fp) return;
    if (!g_emit_lines) {
        g_emit_lines = xmalloc((size_t)EMIT_TILE * EMIT_LINE_MAX);
        g_emit_fps   = xmalloc((size_t)EMIT_TILE * sizeof(uint64_t));
        g_emit_lens  = xmalloc((size_t)EMIT_TILE * sizeof(int));
        g_emit_corner = xmalloc((size_t)EMIT_TILE);
        g_emit_rsv    = xmalloc((size_t)EMIT_TILE);
        g_emit_sc     = xmalloc((size_t)EMIT_TILE * sizeof *g_emit_sc);
    }
    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    for (uint32_t base = 0; base < kept && g_emit_count < EMIT_MAX && !g_stop;
         base += EMIT_TILE) {
        uint32_t tile = kept - base < (uint32_t)EMIT_TILE
                      ? kept - base : (uint32_t)EMIT_TILE;
        #pragma omp parallel for schedule(static) num_threads(nt)
        for (uint32_t k = 0; k < tile; k++) {
            const PoolEntry *pe = &ctx->pool[ctx->keep[base + k]];
            RowChoice rows[EDGE_LEN];
            rows[row] = pe->mv;
            collect_rows(ctx, &beam[pe->parent], rows);
            g_emit_fps[k] = board_fingerprint(rows, row);
            g_emit_lens[k] = prepare_board(rows, row,
                                           (pe->flags & FLAG_ORIENT_SET)
                                               ? (int)(pe->flags & FLAG_ORIENT_MASK) : -1,
                                           NULL, g_emit_lines + (size_t)k * EMIT_LINE_MAX,
                                           &g_emit_sc[k]);
            if (g_corners_on)
                g_emit_corner[k] = corner_emit_code(&beam[pe->parent], &pe->mv, row,
                    (pe->flags & FLAG_ORIENT_SET) ? (int)(pe->flags & FLAG_ORIENT_MASK) : -1);
            if (g_top_n) {
                uint64_t u[4];
                memcpy(u, beam[pe->parent].used, sizeof u);
                for (int i = 0; i < EDGE_LEN; i++) used_set(u, g_cat[pe->mv.ci[i]].piece_id);
                g_emit_rsv[k] = (uint8_t)top_free(u);
            }
        }
        for (uint32_t k = 0; k < tile && g_emit_count < EMIT_MAX; k++) {
            if (!htable_insert(g_emit_fps[k])) continue;
            const uint64_t at = emit_board_line(g_emit_lines + (size_t)k * EMIT_LINE_MAX,
                                                (size_t)g_emit_lens[k]);
            g_stats.emitted_total++;
            if (!dive_form()) { g_score_hist[g_emit_sc[k]]++; top_add(&g_top_score, g_emit_sc[k], at); }
            if (g_corners_on) tc_tally(g_emit_corner[k]);
            if (g_top_n) rsv_tally(g_emit_rsv[k]);
        }
    }
}

/* -- --backtrack_row: exhaustive search from the row-N candidates ----------- */

/* The beam stops at row N = --backtrack_row, expanded as a stop row, and every
   row-N candidate becomes the root of an exhaustive depth-first search that
   fills rows N+1..--stop_row one cell at a time in row-major order:

     col 0      the configuration's fixed left column (g_cur_left);
     cols 1-14  every inner catalog orientation matching the left and bottom
                colours (g_lb_bucket), not yet used;
     col 15     every terminal of the border's own right-edge pool
                (g_edge_term, so --free_edges widens it exactly as it widens the
                database) matching the left and bottom colours.

   Clues the search reaches follow expand_clue_row / expand_clued: a committed
   board takes its orientation's pins (the clue piece on its cell, the colour
   it will sit on one row below); an uncommitted board branches once per
   enabled orientation pinned on the row and may also go on unpinned only while
   row < g_clue_last_assign. The row-13 corner clues are never pinned, so
   nothing about them constrains row 12. Each completed row is committed with
   commit_row and must pass parity_ok, the beam's own exact test.

   Under --lambda_corners every committed row (and the root) must also keep at
   least one top corner buildable: in the board's clue frame, some TL block or
   some TR block is still alive (none of its pieces used, a top-border witness
   pair free under --free_edges, the row-12 junction met at row 12). Only a row
   that kills BOTH corners ends the path; the beam's corner term is unchanged,
   and every emitted board keeps at least one corner closable. Each level
   keeps the alive blocks of its parent's lists only (a used piece never comes
   back), so the test gets cheaper as the search climbs.

   Nothing is scored and nothing is selected: every board that completes the
   stop row is emitted, in root rank order and, within a root, in the order
   the search finds them -- so the file does not depend on the thread count.

   PARALLELISM. The roots' subtrees are wildly uneven: most die within a few
   cells and a few run to hundreds of thousands of boards. So there is no
   barrier anywhere. Threads claim roots in rank order, a window of them ahead
   of the oldest root not yet written; a root's boards are written as soon as it
   and every root before it are done. A thread that finds nothing to claim --
   the roots are exhausted, or the window waits on one slow root -- is HUNGRY,
   and a search that reaches a row boundary while any thread is hungry hands
   the subtree above that row to the job queue instead of descending itself,
   leaving a placeholder in its output. Outputs are flattened placeholder by
   placeholder, so the boards come out in exactly the serial search's order and
   the counts are the serial search's counts. */

/* -- Extending a stop-row board (--extend_nodes) ----------------------------- *

   Every board the backtracker completes at the stop row S goes on, before it is
   written or dived, with an exhaustive zero-break search over the inner cells
   above it -- rows S+1..14, cols 1..14 -- in COLUMN-major order: column 1 bottom
   up, then column 2, and so on. The board is written from the deepest prefix
   the search reaches (the first found at that depth, so the output does not
   depend on the thread count), still one line per stop-row board. Growing by
   columns leaves the unfilled cells, and so the dives' breaks, in the top-right
   corner; the right column and the top border above S are left to the dives.

   Every cell is checked on its own: an unused piece matching the left and
   bottom colours (g_lb_bucket); on row 14, a top colour still carried by an
   unplaced piece of the top-border pool (the rotations row's top border, or
   every unused edge under --free_edges), so no cell forces a break at the top
   border; next to a clue cell, the colour the clue will show. A clue cell in
   the region takes its piece at its spin when the board's orientation is
   known, and ends the extension when it is not. At most --extend_nodes
   placements per board.

   --free_top_clue turns the two row-13 clue cells into ordinary cells and lets
   the top-left clue go anywhere in the region; the top-right clue stays held
   (it is left for the dives, see board_arrays). --random_edges samples the left
   column as part of the configuration, but the board is written without it
   above the stop row, so there the extension chooses column 0 too: the
   sampled edges above S are released, and column 0 and column 1 are filled
   together, row by row (a frame-left edge chained on the column-0 top below,
   then the inner piece next to it), before columns 2..14. An edge placed in
   column 0 leaves the top-border pool.

   The region's clue cells, the pieces it may use although the board holds
   them, and its top-border pool are defined once below (g_ext_fix,
   ext_release_mask, ext_avail) and shared with the strip check and the
   stop-row test, so the three always agree on what the extension can do.

   --cap_top (on by default) places the top-left border inside the search: the
   region visits (15,c) right after (14,c) -- the TL corner on (15,0)
   (rotations mode: the fixed one, already on the board; --random_edges:
   either corner not on the board, its bottom on column 0's row-14 top), then
   top edges (15,1), (15,2), ... each unused, frame up, its inner colour the
   row-14 top below and its left frame colour its neighbour's right one. A
   prefix ending on a row-14 cell (or on the corner) is never kept
   (ext_keepable), so a filled row-14 cell is always closed above and nothing
   placed later can break against it there. The price is length: a board's
   extension may be shorter than under --cap_top 0, and its whole columns
   (--backtrack_min_col) are the capped ones. */

/* Per orientation + 1 (0 = not yet known), per cell above the stop row: the
   catalog index of the clue the extension must place there, -2 for a clue
   cell of unknown orientation (the extension stops there), -1 otherwise. Rows
   up to the stop row are -1. Built once by ext_fix_init. */
static int16_t g_ext_fix[5][NUM_PIECES];

static void ext_fix_init(void) {
    for (int oi = 0; oi < 5; oi++) {
        const int orient = oi - 1;
        int16_t *fix = g_ext_fix[oi];
        for (int i = 0; i < NUM_PIECES; i++) fix[i] = -1;
        if (!g_clue_mask) continue;
        for (int k = 0; k < CLUE_N; k++) {
            if (!clue_on(k)) continue;
            if (g_free_top_clue && k >= CLUE_N_REACHABLE) continue;
            for (int o = 0; o < 4; o++) {
                if (!(g_clue_orients & (1u << o))) continue;
                if (orient >= 0 && o != orient) continue;
                const ClueCell *cc = &g_clue[o][k];
                if (cc->row <= g_stop_row || cc->row > EDGE_LEN) continue;
                fix[cc->row * PUZZLE_SIDE + cc->col] =
                    orient >= 0 ? (int16_t)g_clue_ci[o][k] : (int16_t)-2;
            }
        }
    }
}

static inline const int16_t *ext_fix_of(int orient) { return g_ext_fix[orient + 1]; }

/* Pieces a board holds that the extension may still place: the sampled left
   column above the stop row (--random_edges) and the orientation's top-left
   row-13 clue (--free_top_clue; the top-right one stays held). */
static void ext_release_mask(int orient, uint64_t rel[4]) {
    rel[0] = rel[1] = rel[2] = rel[3] = 0;
    if (g_random_edges)
        for (int r = (int)g_stop_row + 1; r <= EDGE_LEN; r++) used_set(rel, g_cur_left->p[r]->piece_id);
    if (g_free_top_clue && orient >= 0) used_set(rel, g_clue[orient][CLUE_TOP_LEFT].piece);
}

/* The top-border pool by inner colour, for a board whose unavailable pieces
   are `used` (releases already taken out). */
static void ext_avail(const uint64_t used[4], int avail[NUM_COLORS_TOTAL]) {
    memset(avail, 0, NUM_COLORS_TOTAL * sizeof avail[0]);
    if (g_free_edges) {
        for (int t = 0; t < g_edge_term_count; t++)
            if (!used_test(used, g_edge_term[t].piece_id) && color_is_inner(g_edge_term[t].left))
                avail[g_edge_term[t].left]++;
    } else {
        for (int c = COLOR_MIN; c <= COLOR_MAX; c++) avail[c] = g_top_border_inner_count[c];
    }
}

static inline int ext_cols_n(int n, int stop);
static inline int ext_columns(const Ext *x, int stop);

typedef struct {
    uint64_t used[4];
    int      avail[NUM_COLORS_TOTAL];     /* top-border pool, by inner colour */
    const int16_t *fix;                   /* per cell: clue catalog index, -1 free, -2 stop */
    uint8_t  topc[NUM_PIECES], rgtc[NUM_PIECES];   /* colours a placed region cell shows */
    uint8_t  cell[EXT_REG_MAX];           /* the region, in visit order */
    uint16_t cur[EXT_REG_MAX];
    const uint8_t *rtop;
    uint8_t  top0;                        /* --random_edges: column 0's top at the stop row */
    int      nreg, best, stop;
    uint64_t nodes, cap;
    Ext     *out;
    /* --cap_top: the row-15 piece placed at each depth of the path (the
       region visits (15,c) right after (14,c)), and the corners that may sit
       on (15,0) (--random_edges). */
    uint16_t cpid[EXT_REG_MAX];
    uint8_t  crot[EXT_REG_MAX];
    int      ncorner;
    uint16_t corner_pid[2];
    uint8_t  corner_rot[2], corner_bot[2], corner_rgt[2];
    /* The second pass (--incomplete_top with --backtrack_row, ext_phase2): the
       first force_n cells replay the first pass's path (fcur, and the cap pieces
       fcpid/fcrot), and one joint may break at a depth >= brk_from (brk_at: the
       depth of the break on the current path, -1 none). bcpid/bcrot keep the
       best path's cap pieces per depth, for the replay. */
    int      force_n, brk_from, brk_at;
    bool     brk_on;
    uint16_t fcur[EXT_REG_MAX], fcpid[EXT_REG_MAX], bcpid[EXT_REG_MAX];
    uint8_t  fcrot[EXT_REG_MAX], bcrot[EXT_REG_MAX];
} ExtCtx;

/* Is depth d replaying the first pass, and is ci (or the cap piece pid/rot)
   not what it placed there? */
static inline bool ext_not_forced(const ExtCtx *e, int d, uint16_t ci) {
    return d < e->force_n && e->fcur[d] != ci;
}
static inline bool ext_not_forced_cap(const ExtCtx *e, int d, uint16_t pid, uint8_t rot) {
    return d < e->force_n && (e->fcpid[d] != pid || e->fcrot[d] != rot);
}
/* May depth d take the path's one break? */
static inline bool ext_may_break(const ExtCtx *e, int d) {
    return e->brk_on && e->brk_at < 0 && d >= e->brk_from && d >= e->force_n;
}

/* Done: every region cell filled (under --cap_top the region holds the cap). */
static inline bool ext_done(const ExtCtx *e) {
    return e->best == e->nreg;
}

/* --cap_top: may the first d cells of the path be the board's extension? Not
   when the last one is a row-14 cell or the --random_edges corner (15,0): the
   top edge above it would be missing, and whatever later went there would
   break against it. A column that stops below row 14 is fine. */
static inline bool ext_keepable(const ExtCtx *e, int d) {
    if (!g_cap_top) return true;
    const int last = e->cell[d - 1], r = last / PUZZLE_SIDE;
    return r < EDGE_LEN || (r == PUZZLE_SIDE - 1 && last % PUZZLE_SIDE > 0);
}

/* The cap of the first d cells of the path, into out->cap. */
static void ext_record_cap(ExtCtx *e, int d) {
    Cap *cap = &e->out->cap;
    cap->n = 0;
    for (int k = 0; k < d; k++) {
        if (e->cell[k] / PUZZLE_SIDE != PUZZLE_SIDE - 1) continue;
        cap->cell[cap->n] = e->cell[k];
        cap->pid[cap->n] = e->cpid[k]; cap->rot[cap->n] = e->crot[k];
        cap->n++;
    }
}

static void ext_dfs(ExtCtx *e, int d);

static inline void ext_place(ExtCtx *e, int d, int cell, uint16_t ci) {
    const Oriented *o = ext_or(ci);
    e->cur[d] = ci;
    e->topc[cell] = o->top;
    e->rgtc[cell] = o->right;
    ext_dfs(e, d + 1);
}

/* Column 0 above the stop row (--random_edges): a frame-left edge whose bottom
   meets the column-0 top below it. */
static void ext_dfs_col0(ExtCtx *e, int d, int cell, int r) {
    const int B = (r == e->stop + 1) ? e->top0 : e->topc[cell - PUZZLE_SIDE];
    /* Pass 0 the matched edges; pass 1, the one break, its bottom joint. */
    for (int pass = 0; pass < 2; pass++) {
        if (pass && !ext_may_break(e, d)) return;
        for (int k = 0; k < g_edge_left_n; k++) {
            const Oriented *o = &g_edge_left[k];
            if ((o->bottom != B) != (pass == 1) || !color_is_inner(o->right)) continue;
            if (used_test(e->used, o->piece_id)) continue;
            if (ext_not_forced(e, d, (uint16_t)(CATALOG_SIZE + k))) continue;
            if (e->nodes >= e->cap) return;
            e->nodes++;
            used_set(e->used, o->piece_id);
            e->avail[o->right]--;
            if (pass) e->brk_at = d;
            ext_place(e, d, cell, (uint16_t)(CATALOG_SIZE + k));
            if (pass) e->brk_at = -1;
            e->avail[o->right]++;
            used_clear(e->used, o->piece_id);
            if (ext_done(e)) return;
        }
    }
}

/* --cap_top: the row-15 cell (15,c) right above a filled (14,c). (15,0) takes
   the TL corner (--random_edges: either corner off the board, its bottom on
   column 0's row-14 top); (15,c) a top edge, frame up, unused, its inner
   colour the row-14 top below and its left frame colour its left neighbour's
   right one (in rotations mode (15,1) meets the fixed TL corner, and only the
   rotations row's top edges in their own spin qualify). */
static void ext_dfs_cap(ExtCtx *e, int d, int cell, int c) {
    const int below = cell - PUZZLE_SIDE;
    if (c == 0) {
        /* Pass 1: the one break, the corner's bottom joint. */
        for (int pass = 0; pass < 2; pass++) {
            if (pass && !ext_may_break(e, d)) return;
            for (int j = 0; j < e->ncorner; j++) {
                if ((e->corner_bot[j] != e->topc[below]) != (pass == 1)) continue;
                if (ext_not_forced_cap(e, d, e->corner_pid[j], e->corner_rot[j])) continue;
                if (e->nodes >= e->cap) return;
                e->nodes++;
                e->cur[d] = UINT16_MAX;
                e->cpid[d] = e->corner_pid[j]; e->crot[d] = e->corner_rot[j];
                e->topc[cell] = 0; e->rgtc[cell] = e->corner_rgt[j];
                if (pass) e->brk_at = d;
                ext_dfs(e, d + 1);
                if (pass) e->brk_at = -1;
                if (ext_done(e)) return;
            }
        }
        return;
    }
    const int in = e->topc[below];
    if (!color_is_inner(in)) return;
    const int frame = (c == 1 && !g_random_edges) ? g_cur_left->p[PUZZLE_SIDE - 1]->right
                                                  : e->rgtc[cell - 1];
    /* Pass 0: top edges on `in` meeting the frame colour. Pass 1, the one
       break: on `in` against another frame colour, then on another inner
       colour against the frame colour. */
    for (int pass = 0; pass < 2; pass++) {
        if (pass && !ext_may_break(e, d)) return;
        for (int ic = pass ? COLOR_MIN : in; ic <= (pass ? COLOR_MAX : in); ic++) {
            for (int j = 0; j < g_up_by_in_n[ic]; j++) {
                const Oriented *o = &g_edge_up[g_up_by_in[ic][j]];
                const int miss = (o->left != frame) + (ic != in);
                if (miss != pass || used_test(e->used, o->piece_id)) continue;
                if (!g_free_edges && g_spin[o->piece_id] != o->rotation) continue;  /* not a top edge here */
                if (ext_not_forced_cap(e, d, o->piece_id, o->rotation)) continue;
                if (e->nodes >= e->cap) return;
                e->nodes++;
                used_set(e->used, o->piece_id);
                e->avail[ic]--;
                e->cur[d] = UINT16_MAX;
                e->cpid[d] = o->piece_id; e->crot[d] = o->rotation;
                e->topc[cell] = o->top; e->rgtc[cell] = o->right;
                if (pass) e->brk_at = d;
                ext_dfs(e, d + 1);
                if (pass) e->brk_at = -1;
                e->avail[ic]++;
                used_clear(e->used, o->piece_id);
                if (ext_done(e)) return;
            }
        }
    }
}

static void ext_dfs(ExtCtx *e, int d) {
    if (d > e->best && ext_keepable(e, d)) {
        e->best = d;
        memcpy(e->out->ci, e->cur, (size_t)d * sizeof e->cur[0]);
        if (g_cap_top) {
            ext_record_cap(e, d);
            memcpy(e->bcpid, e->cpid, (size_t)d * sizeof e->cpid[0]);
            memcpy(e->bcrot, e->crot, (size_t)d * sizeof e->crot[0]);
        }
        e->out->brk = (e->brk_at >= 0 && e->brk_at < d) ? (int16_t)e->cell[e->brk_at] : (int16_t)-1;
    }
    if (d == e->nreg || e->nodes >= e->cap) return;
    const int cell = e->cell[d], r = cell / PUZZLE_SIDE, c = cell % PUZZLE_SIDE;
    if (r == PUZZLE_SIDE - 1) { ext_dfs_cap(e, d, cell, c); return; }
    if (c == 0) { ext_dfs_col0(e, d, cell, r); return; }
    const int L = (c == 1 && !g_random_edges) ? g_cur_left->right[r] : e->rgtc[cell - 1];
    const int B = (r == e->stop + 1) ? e->rtop[c] : e->topc[cell - PUZZLE_SIDE];
    if (!color_is_inner(L) || !color_is_inner(B)) return;
    const int f = e->fix[cell];
    if (f == -2) return;
    const int up = (r < EDGE_LEN) ? e->fix[cell + PUZZLE_SIDE] : -1;
    const int rt = (c < EDGE_LEN) ? e->fix[cell + 1] : -1;
    const int need_t = up >= 0 ? g_cat[up].bottom : -1;
    const int need_r = rt >= 0 ? g_cat[rt].left : -1;
    if (f >= 0) {                     /* the clue: reserved in used, placed as is */
        const Oriented *o = &g_cat[f];
        const int miss = (o->left != L) + (o->bottom != B)
                       + (need_t >= 0 && o->top != need_t) + (need_r >= 0 && o->right != need_r);
        if (miss > 1 || (miss == 1 && !ext_may_break(e, d))) return;
        e->nodes++;
        if (miss) e->brk_at = d;
        ext_place(e, d, cell, (uint16_t)f);
        if (miss) e->brk_at = -1;
        return;
    }
    const bool top_row = (r == EDGE_LEN);
    /* Pass 0: the matched pieces. Pass 1, the one break: every piece missing
       exactly one joint -- the left colour, the bottom colour, or the colour
       a clue above or to the right will show. */
    for (int pass = 0; pass < 2; pass++) {
        if (pass && !ext_may_break(e, d)) return;
        for (int Lk = pass ? COLOR_MIN : L; Lk <= (pass ? COLOR_MAX : L); Lk++)
            for (int Bk = pass ? COLOR_MIN : B; Bk <= (pass ? COLOR_MAX : B); Bk++) {
                const int lb = (Lk != L) + (Bk != B);
                if (lb > pass) continue;
                const int nb = g_lb_count[Lk][Bk];
                for (int k = 0; k < nb; k++) {
                    const int ci = g_lb_bucket[Lk][Bk][k];
                    const Oriented *o = &g_cat[ci];
                    const int miss = lb + (need_t >= 0 && o->top != need_t)
                                        + (need_r >= 0 && o->right != need_r);
                    if (miss != pass) continue;
                    if (top_row && e->avail[o->top] <= 0) continue;
                    if (used_test(e->used, o->piece_id)) continue;
                    if (ext_not_forced(e, d, (uint16_t)ci)) continue;
                    if (e->nodes >= e->cap) return;
                    e->nodes++;
                    used_set(e->used, o->piece_id);
                    if (top_row) e->avail[o->top]--;
                    if (pass) e->brk_at = d;
                    ext_place(e, d, cell, (uint16_t)ci);
                    if (pass) e->brk_at = -1;
                    if (top_row) e->avail[o->top]++;
                    used_clear(e->used, o->piece_id);
                    if (ext_done(e)) return;
                }
            }
    }
}

/* The cap cells of the best path go to out->cap; out->ci/cell keep the rest,
   in order. */
static void ext_compact(const ExtCtx *e, Ext *out) {
    int n = 0;
    for (int k = 0; k < e->best; k++) {
        if (e->cell[k] / PUZZLE_SIDE == PUZZLE_SIDE - 1) continue;
        out->cell[n] = e->cell[k]; out->ci[n] = out->ci[k]; n++;
    }
    out->n = (uint16_t)n;
}

/* The second pass (--incomplete_top with --backtrack_row): the first pass,
   break-free, reached depth d0 = e->best along out's path and filled at least
   K whole columns. Keep that path's cells in columns <= K (p_K cells), search
   everything above them again, exhaustively and with a fresh node budget, and
   let one joint break at any depth >= d0: every prefix that gets as far as
   the first pass tries every piece at the cell where it is stuck. The deeper
   result wins; on a tie the first pass's. Returns whether the node cap cut
   this pass short. */
static bool ext_phase2(ExtCtx *e, Ext *out, const uint64_t used0[4], int K) {
    const int h = EDGE_LEN - e->stop + (g_cap_top ? 1 : 0);   /* cells per column */
    const int pK = K <= 0 ? 0 : (g_random_edges ? (K + 1) * h : K * h);
    const int d0 = e->best;
    if (d0 >= e->nreg || d0 < pK) return false;
    memcpy(e->fcur, out->ci, (size_t)d0 * sizeof e->fcur[0]);
    memcpy(e->fcpid, e->bcpid, (size_t)d0 * sizeof e->fcpid[0]);
    memcpy(e->fcrot, e->bcrot, (size_t)d0 * sizeof e->fcrot[0]);
    Ext tmp;
    tmp.n = 0; tmp.raw = false; tmp.cap.n = 0; tmp.brk = -1;
    memcpy(e->used, used0, sizeof e->used);
    ext_avail(e->used, e->avail);
    e->out = &tmp;
    e->nodes = 0;
    e->force_n = pK; e->brk_on = true; e->brk_from = d0 > pK ? d0 : pK; e->brk_at = -1;
    ext_dfs(e, 0);
    const bool cut = e->best < e->nreg && e->nodes >= e->cap;
    e->out = out;
    if (e->best > d0) {
        ext_compact(e, &tmp);
        *out = tmp;
    } else {
        e->best = d0;                     /* the caller compacts the first pass */
        e->brk_on = false;
    }
    return cut;
}

/* Extend the stop-row board (used, rtop, orientation) above row `stop` into
   out; returns whether the node cap cut the search short. brk_K >= 0 runs the
   second pass (ext_phase2) when the first fills at least brk_K whole
   columns. */
static bool extend_board(const uint64_t used[4], const uint8_t rtop[PUZZLE_SIDE],
                         int stop, int orient, Ext *out, int brk_K) {
    out->n = 0; out->raw = false; out->cap.n = 0; out->brk = -1;
    if (g_extend_nodes == 0 || stop >= EDGE_LEN) return false;
    ExtCtx e;
    uint64_t rel[4];
    ext_release_mask(orient, rel);
    for (int k = 0; k < 4; k++) e.used[k] = used[k] & ~rel[k];
    uint64_t used0[4];
    memcpy(used0, e.used, sizeof used0);
    e.rtop = rtop; e.stop = stop; e.out = out;
    e.top0 = g_random_edges ? g_cur_left->p[stop]->top : 0;
    e.best = 0; e.nodes = 0; e.cap = ext_cap();
    e.force_n = 0; e.brk_on = false; e.brk_from = 0; e.brk_at = -1;
    e.nreg = 0;
    for (int c = g_random_edges ? 0 : 1; c <= EDGE_LEN; c++) {
        if (g_random_edges && c == 1) continue;               /* filled with column 0 */
        for (int r = stop + 1; r <= EDGE_LEN; r++) {
            e.cell[e.nreg++] = (uint8_t)(r * PUZZLE_SIDE + c);
            if (g_random_edges && c == 0) e.cell[e.nreg++] = (uint8_t)(r * PUZZLE_SIDE + 1);
        }
        if (g_cap_top) {                                      /* the column's row-15 cap */
            e.cell[e.nreg++] = (uint8_t)((PUZZLE_SIDE - 1) * PUZZLE_SIDE + c);
            if (g_random_edges && c == 0) e.cell[e.nreg++] = (uint8_t)((PUZZLE_SIDE - 1) * PUZZLE_SIDE + 1);
        }
    }
    e.fix = ext_fix_of(orient);
    ext_avail(e.used, e.avail);
    e.ncorner = 0;
    if (g_cap_top && g_random_edges) {
        /* The two corners off the board; a pinned --TL takes the corner, a
           pinned --TR keeps its piece for (15,15). */
        const bool pinned = g_fixed_corner_pid[2] >= 0 || g_fixed_corner_pid[3] >= 0;
        const uint16_t cand[2] = { g_cTL.piece_id, g_cTR.piece_id };
        for (int j = 0; j < (pinned ? 1 : 2); j++)
            for (uint8_t sp = 0; sp < 4; sp++)
                if (seed_side(cand[j], sp, 0) == 0 && seed_side(cand[j], sp, 3) == 0) {
                    e.corner_pid[e.ncorner] = cand[j]; e.corner_rot[e.ncorner] = sp;
                    e.corner_bot[e.ncorner] = (uint8_t)seed_side(cand[j], sp, 2);
                    e.corner_rgt[e.ncorner] = (uint8_t)seed_side(cand[j], sp, 1);
                    e.ncorner++;
                    break;
                }
    }
    ext_dfs(&e, 0);
    bool cut = e.best < e.nreg && e.nodes >= e.cap;
    if (brk_K >= 0 && !(e.best == e.nreg)) {
        /* Whole columns of the first pass, as ext_columns counts them. */
        Ext probe = *out;
        ext_compact(&e, &probe);
        if (ext_columns(&probe, stop) >= brk_K) {
            const bool cut2 = ext_phase2(&e, out, used0, brk_K);
            if (e.brk_on) return cut || cut2;     /* the second pass won: out is final */
            cut = cut || cut2;
        }
    }
    ext_compact(&e, out);
    return cut;
}

/* Whole columns an extension of n cells fills, counted from column 1. Under
   --random_edges column 0 is filled alongside column 1, row by row. */
static inline int ext_cols_n(int n, int stop) {
    const int h = EDGE_LEN - stop;
    if (h <= 0) return 0;
    if (!g_random_edges) return n / h;
    return n >= 2 * h ? 1 + (n - 2 * h) / h : 0;
}

/* --cap_top: the whole columns a committed cap closes -- one per top edge; the
   --random_edges corner closes column 0 together with column 1's edge. */
static inline int cap_cols(int cap_n) { return (g_random_edges && cap_n > 0) ? cap_n - 1 : cap_n; }

static inline int ext_columns(const Ext *x, int stop) {
    return g_cap_top ? cap_cols(x->cap.n) : ext_cols_n(x->n, stop);
}

/* -- The layered extension (--backtrack_unlock_right) ------------------------ *

   The stop-row board is the block, rows 0..U-1 whole and rows U..S x columns
   0..W; everything else is the band. The extension grows the band in L-shaped
   layers hugging the block, along one fixed path: layer k goes up column W+k
   from row U (the unlock row) to row S+k, then
   left along row S+k to column 0 (an arm past column or row 15 is left out),
   and the next layer starts again at row 0. Every cell takes an unused piece
   that matches each placed neighbour -- an inner piece inside, an edge with its
   grey side out on the frame, a corner with both grey sides out on a corner
   cell -- so the band never breaks. Any edge may go on any side and any corner
   on any open corner cell: the band gives the configuration's frame back.

   Corner clues whose cell is in the band are on the board before it starts
   (board_arrays writes them home) and the path steps over them. An exact DFS of
   at most --extend_nodes placements keeps the deepest prefix of the path, the
   first found at that depth: a prefix is a fixed set of cells, so the deepest
   is also the best scoring, and the result does not depend on the thread
   count. It never changes the block: other blocks are the backtracker's job. */

#define LX_EMPTY  0xFFu                 /* a face nobody shows yet */
#define LX_INNER  0
#define LX_EDGE   1                     /* + d: an edge cell whose outer side is d */
#define LX_CORNER 5                     /* + j: corner cell j (0 BL, 1 BR, 2 TL, 3 TR) */

typedef struct { uint16_t pid; uint8_t rot; uint8_t f[4]; } LxPiece;   /* faces top, right, bottom, left */
typedef struct {
    int     n, nlayers;
    uint8_t cell[NUM_PIECES];
    int     done[PUZZLE_SIDE + 1];      /* path cells that complete layers 1..k */
} LxPath;
static LxPath   g_lx_path[5];           /* per orientation + 1 (0 = not known) */
static uint8_t  g_lx_kind[NUM_PIECES];
static LxPiece  g_lx_edge[4][NUM_PIECES / 4];
static int      g_lx_edge_n[4];
static LxPiece  g_lx_corner[4][4];
static int      g_lx_corner_n[4];
/* The inner catalog by (right, bottom): the cells the path fills leftwards know
   those two sides, as g_lb_bucket serves the ones it fills upwards. */
static uint16_t g_rb_bucket[NUM_COLORS_TOTAL][NUM_COLORS_TOTAL][MAX_LB_BUCKET];
static uint8_t  g_rb_count[NUM_COLORS_TOTAL][NUM_COLORS_TOTAL];

static void lx_path_build(LxPath *P, int orient) {
    const int S = (int)g_stop_row, W = g_last_inner, U = (int)g_unlock_row;
    bool clue[NUM_PIECES] = { false };
    if (orient >= 0 && (g_clue_mask & CLUE_CORNERS))
        for (int k = 1; k < CLUE_N; k++) {
            const ClueCell *cc = &g_clue[orient][k];
            if (!unlock_in_block(cc->row, cc->col)) clue[cc->row * PUZZLE_SIDE + cc->col] = true;
        }
    P->n = 0; P->nlayers = 0; P->done[0] = 0;
    for (int k = 1; W + k <= PUZZLE_SIDE - 1 || S + k <= PUZZLE_SIDE - 1; k++) {
        const int c = W + k, r = S + k;
        if (c <= PUZZLE_SIDE - 1)
            for (int y = U; y <= (r < PUZZLE_SIDE - 1 ? r : PUZZLE_SIDE - 1); y++)
                if (!clue[y * PUZZLE_SIDE + c]) P->cell[P->n++] = (uint8_t)(y * PUZZLE_SIDE + c);
        if (r <= PUZZLE_SIDE - 1)
            for (int x = (c - 1 < PUZZLE_SIDE - 1 ? c - 1 : PUZZLE_SIDE - 1); x >= 0; x--)
                if (!clue[r * PUZZLE_SIDE + x]) P->cell[P->n++] = (uint8_t)(r * PUZZLE_SIDE + x);
        P->done[k] = P->n; P->nlayers = k;
    }
}

/* The frame pieces by the cells they may take, the (right, bottom) buckets, the
   cell kinds and the paths. Once, after the clue tables and the catalog. */
static void lx_init(void) {
    static const int corner_side[4][2] = { { 2, 3 }, { 2, 1 }, { 0, 3 }, { 0, 1 } };
    for (int p = 0; p < NUM_PIECES; p++) {
        int grey = 0;
        for (int d = 0; d < 4; d++) grey += seed_side((uint32_t)p, 0, d) == 0;
        for (int s = 0; s < 4; s++) {
            LxPiece q = { (uint16_t)p, (uint8_t)s, { 0, 0, 0, 0 } };
            for (int d = 0; d < 4; d++) q.f[d] = (uint8_t)seed_side((uint32_t)p, (uint32_t)s, d);
            if (grey == 1)
                for (int d = 0; d < 4; d++)
                    if (q.f[d] == 0) g_lx_edge[d][g_lx_edge_n[d]++] = q;
            if (grey == 2)
                for (int j = 0; j < 4; j++)
                    if (q.f[corner_side[j][0]] == 0 && q.f[corner_side[j][1]] == 0)
                        g_lx_corner[j][g_lx_corner_n[j]++] = q;
        }
    }
    for (int i = 0; i < g_cat_count; i++) {
        const Oriented *o = &g_cat[i];
        uint8_t *n = &g_rb_count[o->right][o->bottom];
        if (*n >= MAX_LB_BUCKET) fatal("internal: a (right, bottom) bucket holds over %d pieces", MAX_LB_BUCKET);
        g_rb_bucket[o->right][o->bottom][(*n)++] = (uint16_t)i;
    }
    for (int x = 0; x < NUM_PIECES; x++) {
        const int r = x / PUZZLE_SIDE, c = x % PUZZLE_SIDE;
        const bool rb = r == 0 || r == PUZZLE_SIDE - 1, cb = c == 0 || c == PUZZLE_SIDE - 1;
        if (rb && cb)  g_lx_kind[x] = (uint8_t)(LX_CORNER + (r ? 2 : 0) + (c ? 1 : 0));
        else if (r == PUZZLE_SIDE - 1) g_lx_kind[x] = LX_EDGE + 0;
        else if (c == PUZZLE_SIDE - 1) g_lx_kind[x] = LX_EDGE + 1;
        else if (r == 0)               g_lx_kind[x] = LX_EDGE + 2;
        else if (c == 0)               g_lx_kind[x] = LX_EDGE + 3;
        else                           g_lx_kind[x] = LX_INNER;
    }
    for (int oi = 0; oi < 5; oi++) lx_path_build(&g_lx_path[oi], oi - 1);
}

typedef struct {
    uint8_t  face[NUM_PIECES][4];       /* the colour each placed cell shows on each side */
    uint64_t used[4];
    const LxPath *path;
    uint16_t pid[NUM_PIECES];           /* the current path's pieces */
    uint8_t  rot[NUM_PIECES];
    int      best;
    uint64_t nodes, cap;
    Ext     *out;
    /* The second pass (--incomplete_top, lx_phase2): path cells 0..force_n-1
       replay the first pass's pieces (fpid, frot), and one joint may break at
       a depth >= brk_from (brk_at: the depth it broke at, -1 none; best_brk:
       the best prefix's). */
    bool     brk_on;
    int      force_n, brk_from, brk_at, best_brk;
    uint16_t fpid[NUM_PIECES];
    uint8_t  frot[NUM_PIECES];
} LxCtx;

static void lx_dfs(LxCtx *e, int d);

/* Place piece pid at spin rot (faces f) on path cell d (board cell x) if it is
   unused and shows every colour `need` asks for, and search on from there. */
static inline void lx_try(LxCtx *e, int d, int x, const uint8_t need[4],
                          uint16_t pid, uint8_t rot, const uint8_t f[4]) {
    for (int s = 0; s < 4; s++)
        if (need[s] != LX_EMPTY && need[s] != f[s]) return;
    if (used_test(e->used, pid) || e->nodes >= e->cap) return;
    e->nodes++;
    used_set(e->used, pid);
    memcpy(e->face[x], f, 4);
    e->pid[d] = pid; e->rot[d] = rot;
    lx_dfs(e, d + 1);
    memset(e->face[x], LX_EMPTY, 4);
    used_clear(e->used, pid);
}

static inline void lx_try_cat(LxCtx *e, int d, int x, const uint8_t need[4], int ci) {
    const Oriented *o = &g_cat[ci];
    const uint8_t f[4] = { o->top, o->right, o->bottom, o->left };
    lx_try(e, d, x, need, o->piece_id, o->rotation, f);
}

/* The second pass's break: the piece shows every colour `need` asks for but
   exactly one, and the path goes on with that joint broken. */
static inline void lx_try_brk(LxCtx *e, int d, int x, const uint8_t need[4],
                              uint16_t pid, uint8_t rot, const uint8_t f[4]) {
    int miss = 0;
    for (int s = 0; s < 4; s++) miss += need[s] != LX_EMPTY && need[s] != f[s];
    if (miss != 1) return;
    e->brk_at = d;
    lx_try(e, d, x, f, pid, rot, f);      /* f as need: the miss is the point */
    e->brk_at = -1;
}

static inline bool lx_may_break(const LxCtx *e, int d) {
    return e->brk_on && e->brk_at < 0 && d >= e->brk_from && d >= e->force_n;
}

static void lx_dfs(LxCtx *e, int d) {
    if (d > e->best) {
        e->best = d;
        e->best_brk = e->brk_at;
        memcpy(e->out->ci, e->pid, (size_t)d * sizeof e->pid[0]);
        memcpy(e->out->rot, e->rot, (size_t)d);
    }
    if (d == e->path->n || e->nodes >= e->cap) return;
    const int x = e->path->cell[d], r = x / PUZZLE_SIDE, c = x % PUZZLE_SIDE;
    const uint8_t need[4] = {
        r == PUZZLE_SIDE - 1 ? 0 : e->face[x + PUZZLE_SIDE][2],
        c == PUZZLE_SIDE - 1 ? 0 : e->face[x + 1][3],
        r == 0 ? 0 : e->face[x - PUZZLE_SIDE][0],
        c == 0 ? 0 : e->face[x - 1][1] };
    const int kind = g_lx_kind[x];
    const int full = e->path->n;
    if (d < e->force_n) {                 /* the second pass replays the first's prefix */
        uint8_t f[4];
        for (int s = 0; s < 4; s++) f[s] = (uint8_t)seed_side(e->fpid[d], e->frot[d], s);
        lx_try(e, d, x, need, e->fpid[d], e->frot[d], f);
        return;
    }
    if (kind >= LX_CORNER) {
        const int j = kind - LX_CORNER;
        for (int k = 0; k < g_lx_corner_n[j] && e->best < full; k++)
            lx_try(e, d, x, need, g_lx_corner[j][k].pid, g_lx_corner[j][k].rot, g_lx_corner[j][k].f);
    } else if (kind >= LX_EDGE) {
        const int s = kind - LX_EDGE;
        for (int k = 0; k < g_lx_edge_n[s] && e->best < full; k++)
            lx_try(e, d, x, need, g_lx_edge[s][k].pid, g_lx_edge[s][k].rot, g_lx_edge[s][k].f);
    } else if (need[3] != LX_EMPTY && need[2] != LX_EMPTY) {           /* going up */
        for (int k = 0; k < g_lb_count[need[3]][need[2]] && e->best < full; k++)
            lx_try_cat(e, d, x, need, g_lb_bucket[need[3]][need[2]][k]);
    } else if (need[1] != LX_EMPTY && need[2] != LX_EMPTY) {           /* going left */
        for (int k = 0; k < g_rb_count[need[1]][need[2]] && e->best < full; k++)
            lx_try_cat(e, d, x, need, g_rb_bucket[need[1]][need[2]][k]);
    } else if (need[2] != LX_EMPTY) {                                  /* a layer's turn */
        for (int L = COLOR_MIN; L <= COLOR_MAX && e->best < full; L++)
            for (int k = 0; k < g_lb_count[L][need[2]] && e->best < full; k++)
                lx_try_cat(e, d, x, need, g_lb_bucket[L][need[2]][k]);
    } else {
        for (int i = 0; i < g_cat_count && e->best < full; i++) lx_try_cat(e, d, x, need, i);
    }
    /* The one break, after every matched piece: any piece of the cell's kind
       that misses exactly one of the faces around it. */
    if (!lx_may_break(e, d)) return;
    if (kind >= LX_CORNER) {
        const int j = kind - LX_CORNER;
        for (int k = 0; k < g_lx_corner_n[j] && e->best < full; k++)
            lx_try_brk(e, d, x, need, g_lx_corner[j][k].pid, g_lx_corner[j][k].rot, g_lx_corner[j][k].f);
    } else if (kind >= LX_EDGE) {
        const int s = kind - LX_EDGE;
        for (int k = 0; k < g_lx_edge_n[s] && e->best < full; k++)
            lx_try_brk(e, d, x, need, g_lx_edge[s][k].pid, g_lx_edge[s][k].rot, g_lx_edge[s][k].f);
    } else {
        for (int i = 0; i < g_cat_count && e->best < full; i++) {
            const Oriented *o = &g_cat[i];
            const uint8_t f[4] = { o->top, o->right, o->bottom, o->left };
            lx_try_brk(e, d, x, need, o->piece_id, o->rotation, f);
        }
    }
}

/* The second pass (--incomplete_top): the first, break-free, reached depth
   d0 = e->best along the path into out and completed layers 1..need (pK path
   cells). Keep its first pK cells, search everything after them again,
   exhaustively and with a fresh node budget, and let one joint break at any
   depth >= d0: every prefix that gets as far as the first pass tries every
   piece at the cell where it is stuck. The deeper result wins; on a tie the
   first pass's. Returns whether the node cap cut this pass short. */
static bool lx_phase2(LxCtx *e, Ext *out, int need) {
    const LxPath *P = e->path;
    const int pK = P->done[need], d0 = e->best;
    if (d0 >= P->n || d0 < pK) return false;
    memcpy(e->fpid, out->ci, (size_t)pK * sizeof e->fpid[0]);
    memcpy(e->frot, out->rot, (size_t)pK);
    static _Thread_local Ext tmp;
    e->out = &tmp;
    e->best = 0; e->nodes = 0;
    e->brk_on = true; e->force_n = pK; e->brk_from = d0 > pK ? d0 : pK; e->brk_at = -1;
    lx_dfs(e, 0);
    const bool cut = e->best < P->n && e->nodes >= e->cap;
    e->out = out;
    if (e->best > d0 && e->best_brk >= 0) {
        memcpy(out->ci, tmp.ci, (size_t)e->best * sizeof out->ci[0]);
        memcpy(out->rot, tmp.rot, (size_t)e->best);
        out->brk = (int16_t)P->cell[e->best_brk];
    } else {
        e->best = d0;
    }
    return cut;
}

/* Extend the stop-row board rows[0..stop] (orientation orient) along its path
   into out; *layers gets the whole layers it fills. brk_need >= 0 runs the
   second pass (lx_phase2) when the first completes layers 1..brk_need.
   Returns whether the node cap cut the search short. */
static bool layer_extend(const RowChoice rows[EDGE_LEN], int stop, int orient,
                         Ext *out, int *layers, int brk_need) {
    out->n = 0; out->raw = true; out->cap.n = 0; out->brk = -1;
    *layers = 0;
    const LxPath *P = &g_lx_path[orient + 1];
    if (g_extend_nodes == 0 || P->n == 0) return false;
    uint32_t pos[NUM_PIECES], rot[NUM_PIECES];
    board_arrays(rows, stop, ROWMASK_FULL, orient, NULL, pos, rot);
    LxCtx e;
    memset(e.face, LX_EMPTY, sizeof e.face);
    memset(e.used, 0, sizeof e.used);
    for (int p = 0; p < NUM_PIECES; p++) {
        if (pos[p] >= NUM_PIECES) continue;
        used_set(e.used, (uint16_t)p);
        for (int d = 0; d < 4; d++) e.face[pos[p]][d] = (uint8_t)seed_side((uint32_t)p, rot[p], d);
    }
    e.path = P; e.best = 0; e.nodes = 0; e.cap = ext_cap(); e.out = out;
    e.brk_on = false; e.force_n = 0; e.brk_from = 0; e.brk_at = -1; e.best_brk = -1;
    lx_dfs(&e, 0);
    bool cut = e.best < P->n && e.nodes >= e.cap;
    if (brk_need >= 0 && brk_need <= P->nlayers) cut = lx_phase2(&e, out, brk_need) || cut;
    out->n = (uint16_t)e.best;
    for (int k = 0; k < e.best; k++) out->cell[k] = P->cell[k];
    while (*layers < P->nlayers && P->done[*layers + 1] <= e.best) (*layers)++;
    return cut;
}

/* -- The column check (--backtrack_min_col K >= 1) --------------------------- *

   Under --backtrack_min_col K a board is written only if its extension fills
   columns 1..K of rows S+1..14, so its column 1 runs whole from row 1 to row
   14. The row-major search fills every column of the rows up to S; so a partial
   board whose row r has its column-1 piece placed can lead to a written board
   only if column 1 can still be stacked from row r+1 to row 14. The check
   searches for one such stack, exactly as the board will have to build it:

     - each piece fits the left column's colour beside it and the top of the
       piece below; no piece is used twice, and none the board already holds;
     - under --random_edges, column 0 above the stop row is chosen too, as the
       extension chooses it: a frame-left edge on the column-0 top below, its
       inner colour the left colour of column 1 (rows up to S keep the
       configuration's sampled column);
     - row 14's top must be a colour the top-border pool still carries, the
       column-0 edges of the stack taken out of that pool;
     - the column-1 cell next to a clue cell the extension will fill shows the
       clue the colour it needs.

   Nothing else is asked (not the pins of rows <= S, not the columns to the
   right), and the pieces the extension may release (ext_release_mask) count as
   free, so every board the extension would keep has such a stack: a partial
   row without one is cut and no written board is lost. Checks that exceed
   COL_BUDGET steps answer "unknown" and cut nothing.

   Two caches keep the search short. A state (row, column-0 top, column-1 top)
   that failed with some pieces taken fails with any more taken, so a dead
   state is stored with the pieces taken then and recognised whenever they are
   all taken again; a stack found is stored with its pieces and stands again
   while none of them is taken (and its row-14 top is still in the pool). Both
   are emptied at the start of every job and at the rows where a subtree may be
   handed to another thread, so a check's answer -- budget included -- never
   depends on the thread count.

   Measured, the check halves the backtracker's nodes or better and cuts its
   time by about 40% (PROJECT_E555.md 5.10); wider strips (columns 1..W,
   pieces reused between rows) cut more boards but cost more than they saved,
   and so did building strip rows from the chain database's records. */
#define COL_DBITS  16
#define COL_LBITS  14
#define COL_BUDGET 50000u

typedef struct { uint64_t key; uint64_t taken[4]; uint32_t epoch; } ColDead;
typedef struct { uint64_t key; uint64_t mask[4]; uint32_t epoch; uint8_t t14, own; } ColLive;

typedef struct {
    ColDead  *dead;                       /* direct-mapped, lossy */
    ColLive  *live;
    uint32_t  epoch;
    uint64_t  used[4];                    /* pieces taken: the board's, less releases, and the stack's */
    int       avail[NUM_COLORS_TOTAL];    /* top-border pool, less the stack's column-0 edges */
    const int16_t *fix;                   /* the extension's clue cells */
    uint64_t  kbits;                      /* orientation bits of every key */
    int       stop;
    uint64_t  steps;
    bool      unknown;                    /* the budget ran out */
    uint64_t  wit[4];                     /* the stack found, from the current state up */
    uint8_t   t14, own;                   /* its row-14 top; its column-0 edges of that colour */
} ColCheck;

static ColCheck *col_new(void) {
    ColCheck *s = xmalloc(sizeof *s);
    memset(s, 0, sizeof *s);
    s->dead = xmalloc(((size_t)1 << COL_DBITS) * sizeof *s->dead);
    memset(s->dead, 0, ((size_t)1 << COL_DBITS) * sizeof *s->dead);
    s->live = xmalloc(((size_t)1 << COL_LBITS) * sizeof *s->live);
    memset(s->live, 0, ((size_t)1 << COL_LBITS) * sizeof *s->live);
    s->epoch = 1;
    return s;
}

/* Empty both caches: at the start of a job and at the rows where a subtree may
   be handed to another thread. */
static void col_forget(ColCheck *s) {
    if (++s->epoch == 0) {
        memset(s->dead, 0, ((size_t)1 << COL_DBITS) * sizeof *s->dead);
        memset(s->live, 0, ((size_t)1 << COL_LBITS) * sizeof *s->live);
        s->epoch = 1;
    }
}

static inline uint64_t col_key(const ColCheck *s, int row, int c0, int b) {
    return (uint64_t)row | ((uint64_t)(c0 & 7) << 4) | ((uint64_t)(b & 31) << 7) | s->kbits;
}

static inline bool col_dead(const ColCheck *s, uint64_t key) {
    const ColDead *e = &s->dead[splitmix64(key) & (((uint64_t)1 << COL_DBITS) - 1)];
    if (e->key != key || e->epoch != s->epoch) return false;
    return !((e->taken[0] & ~s->used[0]) | (e->taken[1] & ~s->used[1])
           | (e->taken[2] & ~s->used[2]) | (e->taken[3] & ~s->used[3]));
}

static inline void col_bury(ColCheck *s, uint64_t key) {
    ColDead *e = &s->dead[splitmix64(key) & (((uint64_t)1 << COL_DBITS) - 1)];
    e->key = key; e->epoch = s->epoch;
    memcpy(e->taken, s->used, sizeof e->taken);
}

static bool col_alive(ColCheck *s, uint64_t key) {
    const ColLive *e = &s->live[splitmix64(key) & (((uint64_t)1 << COL_LBITS) - 1)];
    if (e->key != key || e->epoch != s->epoch) return false;
    if ((e->mask[0] & s->used[0]) | (e->mask[1] & s->used[1])
        | (e->mask[2] & s->used[2]) | (e->mask[3] & s->used[3])) return false;
    if (s->avail[e->t14] - e->own < 1) return false;
    for (int k = 0; k < 4; k++) s->wit[k] |= e->mask[k];
    s->t14 = e->t14; s->own = e->own;
    return true;
}

static inline void col_remember(ColCheck *s, uint64_t key) {
    ColLive *e = &s->live[splitmix64(key) & (((uint64_t)1 << COL_LBITS) - 1)];
    e->key = key; e->epoch = s->epoch;
    memcpy(e->mask, s->wit, sizeof e->mask);
    e->t14 = s->t14; e->own = s->own;
}

static bool col_reach(ColCheck *s, int row, int c0, int b);

/* Column 1 of `row`, its left neighbour showing L, the piece below showing B;
   c0n is the column-0 top this row hands up. */
static bool col_cell(ColCheck *s, int row, int L, int B, int c0n) {
    if (++s->steps > COL_BUDGET) { s->unknown = true; return true; }
    if (!color_is_inner(L) || !color_is_inner(B)) return false;
    const int x = row * PUZZLE_SIDE + 1;
    const int rf = s->fix[x + 1];
    const int need_r = rf >= 0 ? g_cat[rf].left : -1;
    const bool top = (row == EDGE_LEN);
    const int nb = g_lb_count[L][B];
    for (int k = 0; k < nb; k++) {
        const Oriented *o = &g_cat[g_lb_bucket[L][B][k]];
        const uint16_t pid = o->piece_id;
        if (need_r >= 0 && o->right != need_r) continue;
        if (used_test(s->used, pid)) continue;
        if (top && s->avail[o->top] <= 0) continue;
        bool ok = true;
        if (top) { s->t14 = o->top; s->own = 0; }
        else {
            used_set(s->used, pid);
            ok = col_reach(s, row + 1, c0n, o->top);
            used_clear(s->used, pid);
        }
        if (s->unknown) return true;
        if (ok) { used_set(s->wit, pid); return true; }
    }
    return false;
}

/* Can column 1 (and, above the stop row under --random_edges, column 0) be
   stacked from `row` -- column-1 bottom b, column-0 bottom c0 -- to row 14? */
static bool col_reach(ColCheck *s, int row, int c0, int b) {
    const uint64_t key = col_key(s, row, c0, b);
    if (col_dead(s, key)) return false;
    if (col_alive(s, key)) return true;
    bool ok = false;
    if (g_random_edges && row > s->stop) {
        for (int k = 0; k < g_edge_left_n && !ok; k++) {     /* column 0 above S */
            const Oriented *o = &g_edge_left[k];
            if (o->bottom != c0 || !color_is_inner(o->right)) continue;
            if (used_test(s->used, o->piece_id)) continue;
            used_set(s->used, o->piece_id); s->avail[o->right]--;
            ok = col_cell(s, row, o->right, b, o->top);
            s->avail[o->right]++; used_clear(s->used, o->piece_id);
            if (s->unknown) return true;
            if (ok) { used_set(s->wit, o->piece_id); s->own += (o->right == s->t14); }
        }
    } else {
        const int c0n = (g_random_edges && row == s->stop) ? g_cur_left->p[row]->top : 0;
        ok = col_cell(s, row, g_cur_left->right[row], b, c0n);
        if (s->unknown) return true;
    }
    if (ok) { col_remember(s, key); return true; }
    col_bury(s, key);
    return false;
}

/* One search job's output: formatted boards and, between them, the outputs of
   the subtrees the job handed to the queue (kid[i] goes before board kid_at[i]). */
/* --sideburns: what one thread's searches did (sb_board), summed into
   g_sb_run after every configuration. */
typedef struct {
    uint64_t boards, dropped, dead[2], left, right, both, tickets, ceiling, cut;
    uint64_t refills, refills_max, released, nodes;
    uint64_t part, pboards, cells;        /* partials written (--incomplete_top), boards
                                             with one; --center_block: longest runs' cells */
    uint64_t reach[2][PUZZLE_SIDE + 1];   /* boards whose upper window filled rows S+1..r, by band */
    uint64_t wh[4], wall;                 /* --solid: tickets by forced holes (0, 1, 2, 3+), those cut */
    double   t;
} SbStats;
struct SbCtx;

typedef struct BtNode {
    char     *buf; size_t len, cap;       /* board slots, back to back */
    size_t   *off;                        /* start of board i in buf */
    uint64_t *fp;                         /* exact-board fingerprint */
    uint8_t  *cc;                         /* corner code (--lambda_corners) */
    uint8_t  *rs;                         /* TOP reserve pieces left free */
    uint8_t  *ex;                         /* extension cells (--extend_nodes) */
    uint8_t  *cp;                         /* --cap_top: cap cells on row 15 */
    uint8_t  *ly;                         /* --backtrack_unlock_right: whole layers */
    uint16_t *sc;                         /* matched edges (no --end_dive) */
    uint8_t  *pk;                         /* --incomplete_top: 1 = a one-break board,
                                             2 = a top filled in part (PART_TOP) */
    uint8_t  *eb;                         /* ... 1 = its extension used its break */
    uint64_t *pkey;                       /* ... its PART_BRK dedup keys, EDGE_LEN + 1 per board */
    uint32_t  n, ncap;
    struct BtNode **kid;
    uint32_t *kid_at;
    uint32_t  nkid, kidcap;
} BtNode;

typedef struct {
    BeamEntry lvl[EDGE_LEN + 1];          /* lvl[r]: the board with row r committed */
    RowChoice rows[EDGE_LEN];             /* the full move log, rows 1..stop */
    uint64_t  used[EDGE_LEN + 1][4];      /* pieces taken, while row r is being filled */
    int8_t    pin_kind[EDGE_LEN + 1][PUZZLE_SIDE];   /* -1 or PIN_PIECE / PIN_TOPCOLOR */
    uint16_t  pin_val[EDGE_LEN + 1][PUZZLE_SIDE];
    uint8_t   flags[EDGE_LEN + 1];        /* orientation tag row r commits with */
    uint64_t  nodes, fill[EDGE_LEN + 1], cut_parity, cut_corner;
    uint64_t  ext_nodes_cap, cut_mincol;  /* extensions the node cap cut; under --backtrack_min_col */
    uint64_t  cut_score;                  /* --backtrack_unlock_right: under --emit_score */
    /* --incomplete_top: the stop row's one break, its column (-1: none yet) and
       the two colours of the broken joint; one-break boards reaching the
       stop-row checks. */
    int       brk_col, brk_a, brk_b;
    uint64_t  fill_brk, brk_mincol, ext_brk;
    /* --emit_hinges: the open nodes of this job's path, the shared ancestors it
       inherited from the job that handed it off, whether its own node is open,
       the clean stop rows kept for writing or diving, and its best nodes. */
    struct HgOpen   *hg;
    struct HgShared *hg_inh[4];
    int       hg_ninh;
    bool      hg_job_open;
    uint64_t  kept;
    struct HgList   *hg_top;
    /* --lambda_corners: alive live-block indices per level, slot and corner. */
    uint16_t  cn[EDGE_LEN + 1][4][2];
    uint16_t  cl[EDGE_LEN + 1][4][2][TC_MAX_BLOCKS];
    int       root_row;                   /* the level whose corner lists come from the catalog */
    int       split_max;                  /* last row after which a subtree may be handed off */
    uint32_t  root;                       /* the root being searched */
    double    deadline;
    bool      abort;
    BtNode  **out;                        /* where this job's output goes, made on first use */
    /* The column check: partial rows cut, checks whose budget ran out. */
    uint64_t  cut_col, strip_unknown;
    ColCheck *col;
    /* The top-row near-duplicate filter: the last stop row not rejected. */
    RowChoice ref;
    bool      ref_ok;
    uint64_t  near_dup;
    /* --exhaust_inner_color: boards cut (all rules), tests and cuts by rule
       and row, and the survivors' mean marked residual by row. */
    uint64_t  cut_exhaust;
    uint64_t  exin_ck[PUZZLE_SIDE + 1], exin_cut[EXIN_CUTS][PUZZLE_SIDE + 1], exin_resn[PUZZLE_SIDE + 1];
    uint64_t  exin_hl[PUZZLE_SIDE + 1][EXIN_HB], exin_hr[PUZZLE_SIDE + 1][EXIN_HB];   /* --verbose */
    double    exin_res[PUZZLE_SIDE + 1];
    /* --keep_fillable: the probe's histogram of stop-row counts (made on first
       use), and the boards the cut-off dropped. */
    uint32_t *mt_hist;
    uint64_t  mt_cut;
    /* --sideburns: the search's scratch (made on first use) and its counts. */
    struct SbCtx *sb;
    SbStats   sbs;
} BtCtx;

static struct {
    uint64_t roots, roots_emitting, nodes, cut_parity, cut_corner, emitted;
    /* --extend_nodes, over the boards written: extension cells and whole
       columns (sum, max), extensions the node cap cut, boards dropped by
       --backtrack_min_col, and per configuration the deepest extension. */
    uint64_t ext_cells, ext_cols, ext_cap, cut_mincol, dup;
    int      ext_max, ext_cols_max, cfg_ext_max;
    uint64_t cfg_found, cfg_dup, cfg_mincol;   /* this configuration's stop-row boards,
                                           exact repeats, under --backtrack_min_col */
    uint64_t cut_col, strip_unknown, near_dup, cfg_near_dup;   /* the column check, the
                                           near-duplicate filter */
    uint64_t cap_cells, cap_boards;       /* --cap_top over the written boards:
                                           row-15 cells committed, boards */
    uint64_t root_rep, cfg_root_rep;      /* --backtrack_unlock_right: roots dropped as
                                           repeats, the run's and this configuration's */
    uint64_t cut_score, cfg_cut_score;    /* boards under --emit_score, not written */
    uint64_t brk, cfg_brk, brk_mincol;    /* --incomplete_top: one-break stop rows found,
                                           and of them under --backtrack_min_col */
    uint64_t ext_brk_full, ext_brk_part;  /* ... written boards whose extension used its
                                           break: perfect stop rows, one-break ones */
    uint64_t fill[EDGE_LEN + 1];
    double   t;
} g_bt_run;
static SbStats  g_sb_run;                 /* --sideburns, the run's sums */
static uint64_t g_sb_written = 0;         /* --sideburns tickets written (or dived) */

static BtCtx **g_bt_ctx = NULL;
static int     g_bt_nctx = 0;

/* A subtree handed off at a row boundary: the root, the rows it had filled
   above the root (N+1..k) with their orientation tags, and where its output
   goes. k = N is a root as claimed. */
#define BT_SPLIT_ROWS 3                   /* hand-offs happen at rows N+1..N+3 */
#define BT_CLAIM      8                   /* roots claimed at a time */
typedef struct {
    uint32_t  root;
    int       k;
    RowChoice rows[BT_SPLIT_ROWS];
    uint8_t   flags[BT_SPLIT_ROWS];
    BtNode   *out;                        /* a hand-off's node, made when it is handed off */
    BtNode  **out_slot;                   /* a root's: its slot's node, made on first use */
    struct HgShared *anc[BT_SPLIT_ROWS];  /* --emit_hinges: its ancestors' shared counts, rows N..k-1 */
    int       nanc;
} BtJob;

/* A claimed root: its output and the jobs of its tree still to finish. */
typedef struct { BtNode *node; int pending; } BtRoot;

static struct {
    const BeamCtx   *ctx;
    const BeamEntry *beam;
    int       N;
    uint32_t  kept, win;
    double    deadline;
    BtJob    *q;                          /* hand-off queue */
    size_t    qhead, qn, qcap;
    omp_lock_t qlock;
    BtRoot   *slot;                       /* root r lives in slot[r % win] */
    uint32_t  next;                       /* next root to claim */
    uint32_t  cursor;                     /* next root to write */
    omp_lock_t commit;
    bool      abort;
    uint64_t  emitted, roots_emitting, dup;
    BeamEntry border;                     /* --backtrack_unlock_right: the bare border */
    bool      mt_probe;                   /* --keep_fillable: the pass that only counts */
    int       mt_cutoff;                  /* ... stop-row boards below this bin are dropped */
} g_bt;

/* -- Hinges (--emit_hinges N) ------------------------------------------------- *
   A hinge is a node of the search: an accepted row r, N <= r < S, on its fixed
   rows below. Its sets are the rows the search accepted on top of it (rows
   r+1..S, every row check passed), counted while the search runs; nothing the
   search does changes. Each thread keeps the nodes of its path open (HgOpen: its
   counters at entry and a HyperLogLog of the distinct stop rows above). A node
   whose subtree is handed to another thread becomes shared (HgShared): every
   job holding it adds its own counts when it ends, and the last one to let go
   offers it. Sums and register maxima commute, so the counts do not depend on
   the thread count. The best nodes per row are kept per thread, then per
   configuration, per block of N configurations (one per row, appended to
   beam_hinges_<S>.csv) and for the run (HG_KEEP per row, beam_hinges_<S>_best.csv). */
#define HG_KEEP 10                        /* the run's best per row */
#define HG_REGS 256                       /* HyperLogLog registers: ~6.5% error */

static uint32_t g_hinges = 0;             /* --emit_hinges N: configurations per block; 0 = off */

typedef struct {
    uint64_t lv[EDGE_LEN + 1];            /* accepted rows above, by row */
    uint64_t sets, stop, kept, brk;
    uint8_t  hll[HG_REGS];
    bool     cut;                         /* the search stopped early while it was open */
} HgCount;

typedef struct HgShared {
    HgCount   c;
    int       refs;                       /* the inline owner and the jobs holding it */
    int       row;
    uint32_t  root;
    RowChoice rows[BT_SPLIT_ROWS];        /* rows N+1..row */
} HgShared;

typedef struct HgOpen {
    uint64_t  fill0[EDGE_LEN + 1], brk0, kept0;
    uint8_t   hll[HG_REGS];
    bool      hll_on;                     /* hll zeroed: set on its first stop row */
    HgShared *sh;
} HgOpen;

typedef struct {
    uint64_t lv[EDGE_LEN + 1];
    uint64_t sets, stop, kept, brk, distinct, seq, fp;
    uint32_t root;
    int      row, len;
    bool     cut;
    char     cfg[96];
    char     line[EMIT_LINE_MAX];         /* the board, rows 0..row (format_board_tail) */
} HgRec;

typedef struct HgList {
    int    keep;
    int    n[EDGE_LEN + 1];
    HgRec  rec[EDGE_LEN + 1][HG_KEEP];
} HgList;

static struct {
    HgList    *cfg, *block, *run;
    uint64_t   seq, in_block, blocks, lines, cfgs_with;
    FILE      *fp;
    char       path[1152], best_path[1152];
    omp_lock_t lock;
} g_hg;

static HgList *hg_list_new(int keep) {
    HgList *L = xmalloc(sizeof *L);
    memset(L->n, 0, sizeof L->n);
    L->keep = keep;
    return L;
}

/* Better first: more sets, more stop rows, then earlier (configuration, root,
   board fingerprint): a total order, so the lists do not depend on the order
   the nodes were offered in. */
static int hg_cmp(const HgRec *a, const HgRec *b) {
    if (a->sets != b->sets) return a->sets > b->sets ? -1 : 1;
    if (a->stop != b->stop) return a->stop > b->stop ? -1 : 1;
    if (a->seq  != b->seq)  return a->seq  < b->seq  ? -1 : 1;
    if (a->root != b->root) return a->root < b->root ? -1 : 1;
    if (a->fp   != b->fp)   return a->fp   < b->fp   ? -1 : 1;
    return 0;
}

static void hg_list_put(HgList *L, const HgRec *r) {
    HgRec *a = L->rec[r->row];
    const int n = L->n[r->row];
    if (n == L->keep && hg_cmp(r, &a[n - 1]) >= 0) return;
    int i = n < L->keep ? n : n - 1;
    while (i > 0 && hg_cmp(r, &a[i - 1]) < 0) { a[i] = a[i - 1]; i--; }
    a[i] = *r;
    if (n < L->keep) L->n[r->row]++;
}

static uint64_t hg_distinct(const uint8_t *M) {
    double s = 0.0;
    int zeros = 0;
    for (int j = 0; j < HG_REGS; j++) { s += ldexp(1.0, -(int)M[j]); zeros += !M[j]; }
    const double m = HG_REGS, e = 0.7213 / (1.0 + 1.079 / m) * m * m / s;
    if (e <= 2.5 * m && zeros) return (uint64_t)(m * log(m / zeros) + 0.5);
    return (uint64_t)(e + 0.5);
}

/* Offer a final node to this thread's list. A node with nothing above it is no
   hinge. The board is formatted only once the node is in. */
static void hg_offer(BtCtx *x, int row, uint32_t root, const RowChoice rows[EDGE_LEN],
                     const HgCount *c) {
    if (!c->sets) return;
    HgList *L = x->hg_top;
    HgRec r;
    r.sets = c->sets; r.stop = c->stop; r.seq = 0; r.root = root; r.fp = 0;
    const int n = L->n[row];
    if (n == L->keep) {
        const HgRec *w = &L->rec[row][n - 1];
        if (r.sets != w->sets || r.stop != w->stop || r.root != w->root) {
            if (hg_cmp(&r, w) > 0) return;
        } else {
            r.fp = board_fingerprint(rows, row);
            if (hg_cmp(&r, w) >= 0) return;
        }
    }
    if (!r.fp) r.fp = board_fingerprint(rows, row);
    memcpy(r.lv, c->lv, sizeof r.lv);
    r.kept = c->kept; r.brk = c->brk; r.cut = c->cut;
    /* Above row S-1 every stop row is a different row S: exact. */
    r.distinct = row == (int)g_stop_row - 1 ? r.stop : hg_distinct(c->hll);
    if (r.distinct > r.stop) r.distinct = r.stop;
    r.row = row;
    r.cfg[0] = '\0';
    r.len = format_board_tail(rows, row, ROWMASK_FULL, -1, NULL, r.line);
    hg_list_put(L, &r);
}

static void hg_open(BtCtx *x, int row) {
    HgOpen *o = &x->hg[row];
    memcpy(o->fill0, x->fill, sizeof o->fill0);
    o->brk0 = x->fill_brk; o->kept0 = x->kept;
    o->hll_on = false;
    o->sh = NULL;
}

/* What this thread counted above `row` since it opened it. */
static void hg_delta(const BtCtx *x, int row, HgCount *d) {
    const HgOpen *o = &x->hg[row];
    const int S = (int)g_stop_row;
    memset(d->lv, 0, sizeof d->lv);
    d->sets = 0;
    for (int l = row + 1; l <= S; l++) { d->lv[l] = x->fill[l] - o->fill0[l]; d->sets += d->lv[l]; }
    d->stop = d->lv[S];
    d->brk = x->fill_brk - o->brk0;
    d->kept = x->kept - o->kept0;
    if (o->hll_on) memcpy(d->hll, o->hll, sizeof d->hll);
    else memset(d->hll, 0, sizeof d->hll);
    d->cut = x->abort;
}

/* The rows of a shared node: the root's ancestry, the root, rows N+1..row. */
static void hg_rebuild(const HgShared *sh, RowChoice rows[EDGE_LEN]) {
    const int N = g_bt.N;
    const PoolEntry *pe = &g_bt.ctx->pool[g_bt.ctx->keep[sh->root]];
    collect_rows(g_bt.ctx, &g_bt.beam[pe->parent], rows);
    rows[N] = pe->mv;
    for (int r = N + 1; r <= sh->row; r++) rows[r] = sh->rows[r - N - 1];
}

/* Add d to a shared node and let go of it; the last holder offers it. */
static void hg_release(BtCtx *x, HgShared *sh, const HgCount *d) {
    omp_set_lock(&g_hg.lock);
    HgCount *c = &sh->c;
    for (int l = 0; l <= EDGE_LEN; l++) c->lv[l] += d->lv[l];
    c->sets += d->sets; c->stop += d->stop; c->kept += d->kept; c->brk += d->brk;
    for (int j = 0; j < HG_REGS; j++) if (d->hll[j] > c->hll[j]) c->hll[j] = d->hll[j];
    c->cut = c->cut || d->cut;
    const bool last = --sh->refs == 0;
    omp_unset_lock(&g_hg.lock);
    if (!last) return;
    RowChoice rows[EDGE_LEN];
    hg_rebuild(sh, rows);
    hg_offer(x, sh->row, sh->root, rows, &sh->c);
    free(sh);
}

static void hg_settle(BtCtx *x, int row, const HgCount *d) {
    HgShared *sh = x->hg[row].sh;
    if (sh) hg_release(x, sh, d);
    else hg_offer(x, row, x->root, x->rows, d);
}

/* The node of `row` is done on this thread's path. Most nodes have nothing
   above them or too little to enter the list: they cost a few subtractions. */
static void hg_close(BtCtx *x, int row) {
    const HgOpen *o = &x->hg[row];
    if (!o->sh) {
        uint64_t sets = 0;
        for (int l = row + 1; l <= (int)g_stop_row; l++) sets += x->fill[l] - o->fill0[l];
        if (!sets) return;
        const HgList *L = x->hg_top;
        if (L->n[row] == L->keep && sets < L->rec[row][L->keep - 1].sets) return;
    }
    HgCount d;
    hg_delta(x, row, &d);
    hg_settle(x, row, &d);
}

/* A clean stop row: one register of every open node's HyperLogLog. */
static void hg_stop_row(BtCtx *x, int stop) {
    const uint64_t prime = 1099511628211ULL;
    uint64_t h = 14695981039346656037ULL;
    for (int c = 0; c < PUZZLE_SIDE; c++) {
        if (!((block_mask(stop) >> c) & 1u)) continue;
        uint16_t pid; uint8_t rot; board_cell(x->rows, stop, c, &pid, &rot);
        h ^= (uint64_t)pid << 2 | rot; h *= prime;
    }
    h = splitmix64(h);
    const int j = (int)(h & (HG_REGS - 1));
    const uint8_t rho = (uint8_t)(1 + __builtin_ctzll((h >> 8) | (1ULL << 56)));
    /* Row S-1 needs none (exact), unless it is a job's own node: its registers
       go to the job's ancestors. */
    const int hi = x->root_row == stop - 1 ? stop : stop - 1;
    for (int r = x->root_row; r < hi; r++) {
        HgOpen *o = &x->hg[r];
        if (!o->hll_on) { memset(o->hll, 0, sizeof o->hll); o->hll_on = true; }
        if (o->hll[j] < rho) o->hll[j] = rho;
    }
}

/* The subtree above `row` goes to another thread: it holds every node below
   it, those this thread inherited and those open on its path, made shared. */
static void hg_spawn(BtCtx *x, int row, BtJob *j) {
    const int N = g_bt.N;
    j->nanc = 0;
    for (int i = 0; i < x->hg_ninh; i++) j->anc[j->nanc++] = x->hg_inh[i];
    for (int r = x->root_row; r < row; r++) {
        HgOpen *o = &x->hg[r];
        if (!o->sh) {
            HgShared *sh = xmalloc(sizeof *sh);
            memset(&sh->c, 0, sizeof sh->c);
            sh->refs = 1; sh->row = r; sh->root = x->root;
            for (int k = N + 1; k <= r; k++) sh->rows[k - N - 1] = x->rows[k];
            o->sh = sh;
        }
        j->anc[j->nanc++] = o->sh;
    }
    omp_set_lock(&g_hg.lock);
    for (int i = 0; i < j->nanc; i++) j->anc[i]->refs++;
    omp_unset_lock(&g_hg.lock);
}

/* A job is over (or never ran): its own node is done, and what it counted
   goes to every node it inherited. */
static void hg_job_end(BtCtx *x, const BtJob *j) {
    HgCount d;
    if (x->hg_job_open) {
        hg_delta(x, j->k, &d);
        hg_settle(x, j->k, &d);
    } else {
        memset(&d, 0, sizeof d);
        d.cut = x->abort;
    }
    for (int i = 0; i < j->nanc; i++) hg_release(x, j->anc[i], &d);
}

static void hg_job_begin(BtCtx *x, const BtJob *j) {
    if (!x->hg) x->hg = xmalloc((EDGE_LEN + 1) * sizeof *x->hg);
    if (!x->hg_top) x->hg_top = hg_list_new(HG_KEEP);
    x->hg_ninh = j->nanc;
    for (int i = 0; i < j->nanc; i++) x->hg_inh[i] = j->anc[i];
    x->hg_job_open = false;
}

static void hg_write(FILE *fp, const HgRec *r) {
    fprintf(fp, "%s, %d, %" PRIu64 ", %" PRIu64 ", %" PRIu64 ", %" PRIu64 ", %" PRIu64 ", %d, ",
            r->cfg, r->row, r->sets, r->stop, r->distinct, r->kept, r->brk, r->cut ? 1 : 0);
    for (int l = r->row + 1; l <= (int)g_stop_row; l++)
        fprintf(fp, "%s%" PRIu64, l > r->row + 1 ? "/" : "", r->lv[l]);
    fwrite(r->line, 1, (size_t)r->len, fp);
}

static void hg_header(FILE *fp) {
    fprintf(fp, "# hinges of the backtrack search: config, row, sets (rows accepted above it), "
                "stop (clean stop rows), distinct (stop rows, estimated), kept (written or dived), "
                "breaks (one-break stop rows), cut (1: the search stopped early), "
                "levels (sets by row, row+1..%u), then the board: rows 0..row\n", g_stop_row);
}

/* The configuration's search is over: its best nodes, merged from every
   thread's list, go to the block and run lists. */
static void hg_config_collect(int nt) {
    HgList *C = g_hg.cfg;
    memset(C->n, 0, sizeof C->n);
    for (int t = 0; t < nt; t++) {
        HgList *L = g_bt_ctx[t]->hg_top;
        if (!L) continue;
        for (int r = 0; r <= EDGE_LEN; r++)
            for (int i = 0; i < L->n[r]; i++) hg_list_put(C, &L->rec[r][i]);
        memset(L->n, 0, sizeof L->n);
    }
    bool any = false;
    for (int r = 0; r <= EDGE_LEN; r++)
        for (int i = 0; i < C->n[r]; i++) {
            HgRec *h = &C->rec[r][i];
            h->seq = g_hg.seq;
            snprintf(h->cfg, sizeof h->cfg, "%s", g_config_id_str);
            hg_list_put(g_hg.block, h);
            hg_list_put(g_hg.run, h);
            any = true;
        }
    if (any) g_hg.cfgs_with++;
    if (g_verbose && any) {
        printf("[hinge] %s best by row (sets/stop/distinct/kept):", g_config_id_str);
        for (int r = 0; r <= EDGE_LEN; r++)
            if (C->n[r]) {
                const HgRec *h = &C->rec[r][0];
                printf(" r%d:%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "%s", r,
                       h->sets, h->stop, h->distinct, h->kept, h->cut ? "(cut)" : "");
            }
        printf("\n");
        fflush(stdout);
    }
}

static void hg_flush_block(void) {
    for (int r = 0; r <= EDGE_LEN; r++)
        for (int i = 0; i < g_hg.block->n[r]; i++) { hg_write(g_hg.fp, &g_hg.block->rec[r][i]); g_hg.lines++; }
    memset(g_hg.block->n, 0, sizeof g_hg.block->n);
    fflush(g_hg.fp);
    g_hg.blocks++;
    g_hg.in_block = 0;
}

/* After every configuration, searched or not. */
static void hg_config_done(void) {
    if (!g_hinges) return;
    g_hg.seq++;
    if (++g_hg.in_block >= g_hinges) hg_flush_block();
}

static void hg_start(void) {
    if (!g_hinges) return;
    omp_init_lock(&g_hg.lock);
    g_hg.cfg = hg_list_new(HG_KEEP);
    g_hg.block = hg_list_new(1);
    g_hg.run = hg_list_new(HG_KEEP);
    snprintf(g_hg.path, sizeof g_hg.path, "%s/beam_hinges_%u.csv", g_out_dir, g_stop_row);
    snprintf(g_hg.best_path, sizeof g_hg.best_path, "%s/beam_hinges_%u_best.csv", g_out_dir, g_stop_row);
    g_hg.fp = fopen(g_hg.path, "a");
    if (!g_hg.fp) fatal("cannot open %s: %s", g_hg.path, strerror(errno));
    if (ftell(g_hg.fp) == 0) hg_header(g_hg.fp);
    manifest_add(g_hg.path);
    manifest_add(g_hg.best_path);
    printf("[out] hinges -> %s (the best per row of every %u configurations, append), "
           "%s (the run's best %d per row)\n", g_hg.path, g_hinges, g_hg.best_path, HG_KEEP);
}

static void hg_finish(void) {
    if (!g_hinges) return;
    if (g_hg.in_block) hg_flush_block();
    fclose(g_hg.fp);
    FILE *fp = fopen(g_hg.best_path, "w");
    if (!fp) fatal("cannot open %s: %s", g_hg.best_path, strerror(errno));
    hg_header(fp);
    for (int r = 0; r <= EDGE_LEN; r++)
        for (int i = 0; i < g_hg.run->n[r]; i++) hg_write(fp, &g_hg.run->rec[r][i]);
    fclose(fp);
}

static void hg_print_summary(void) {
    if (!g_hinges) return;
    printf("[sum] hinges: %" PRIu64 " configurations (%" PRIu64 " with a hinge), %" PRIu64
           " block(s), %" PRIu64 " lines", g_hg.seq, g_hg.cfgs_with, g_hg.blocks, g_hg.lines);
    bool any = false;
    for (int r = 0; r <= EDGE_LEN; r++)
        if (g_hg.run->n[r]) {
            const HgRec *h = &g_hg.run->rec[r][0];
            printf("%s r%d %" PRIu64 " sets, %" PRIu64 " stop rows (%s%s)", any ? ";" : "; best:",
                   r, h->sets, h->stop, h->cfg, h->cut ? ", cut" : "");
            any = true;
        }
    printf("\n");
}

/* Is some thread out of work? Read without locks: a stale answer only moves a
   hand-off one row boundary earlier or later. */
static inline bool bt_hungry(void) {
    size_t qn; uint32_t next, cursor;
    #pragma omp atomic read
    qn = g_bt.qn;
    #pragma omp atomic read
    next = g_bt.next;
    #pragma omp atomic read
    cursor = g_bt.cursor;
    return qn == 0 && (next >= g_bt.kept || next >= cursor + g_bt.win);
}

static BtNode *bt_node_new(void) {
    BtNode *o = xmalloc(sizeof *o);
    memset(o, 0, sizeof *o);
    return o;
}

/* Most roots emit nothing, so a job's output node is made when first needed. */
static inline BtNode *bt_out(BtCtx *x) {
    if (!*x->out) *x->out = bt_node_new();
    return *x->out;
}

static void bt_node_free(BtNode *o) {
    if (!o) return;
    for (uint32_t i = 0; i < o->nkid; i++) bt_node_free(o->kid[i]);
    free(o->buf); free(o->off); free(o->fp); free(o->cc); free(o->rs); free(o->ex); free(o->cp); free(o->ly); free(o->sc);
    free(o->pk); free(o->pkey); free(o->eb);
    free(o->kid); free(o->kid_at);
    free(o);
}

static void bt_job_push(const BtJob *j) {
    omp_set_lock(&g_bt.qlock);
    if (g_bt.qn == g_bt.qcap) {
        const size_t nc = g_bt.qcap ? g_bt.qcap * 2 : 256;
        BtJob *q = xmalloc(nc * sizeof *q);
        for (size_t i = 0; i < g_bt.qn; i++) q[i] = g_bt.q[(g_bt.qhead + i) % g_bt.qcap];
        free(g_bt.q);
        g_bt.q = q; g_bt.qcap = nc; g_bt.qhead = 0;
    }
    g_bt.q[(g_bt.qhead + g_bt.qn) % g_bt.qcap] = *j;
    #pragma omp atomic write
    g_bt.qn = g_bt.qn + 1;
    omp_unset_lock(&g_bt.qlock);
}

static bool bt_job_pop(BtJob *j) {
    size_t qn;
    #pragma omp atomic read
    qn = g_bt.qn;
    if (!qn) return false;
    bool got = false;
    omp_set_lock(&g_bt.qlock);
    if (g_bt.qn) {
        *j = g_bt.q[g_bt.qhead];
        g_bt.qhead = (g_bt.qhead + 1) % g_bt.qcap;
        #pragma omp atomic write
        g_bt.qn = g_bt.qn - 1;
        got = true;
    }
    omp_unset_lock(&g_bt.qlock);
    return got;
}

/* Hand the subtree above row `row` (just completed in x) to the queue, and
   leave its placeholder at the current end of this job's output. */
static void bt_spawn(BtCtx *x, int row) {
    BtJob j;
    j.root = x->root;
    j.k = row;
    for (int r = g_bt.N + 1; r <= row; r++) {
        j.rows[r - g_bt.N - 1]  = x->rows[r];
        j.flags[r - g_bt.N - 1] = x->lvl[r].flags;
    }
    j.out = bt_node_new();
    BtNode *o = bt_out(x);
    if (o->nkid == o->kidcap) {
        o->kidcap = o->kidcap ? o->kidcap * 2 : 8;
        o->kid    = xrealloc(o->kid, o->kidcap * sizeof *o->kid);
        o->kid_at = xrealloc(o->kid_at, o->kidcap * sizeof *o->kid_at);
    }
    o->kid[o->nkid] = j.out; o->kid_at[o->nkid] = o->n; o->nkid++;
    j.out_slot = NULL;
    j.nanc = 0;
    if (g_hinges) hg_spawn(x, row, &j);
    BtRoot *br = &g_bt.slot[x->root % g_bt.win];
    #pragma omp atomic
    br->pending++;
    bt_job_push(&j);
}

/* Room for one more board slot in o. */
static void bt_out_grow(BtNode *o) {
    if (o->len + EMIT_LINE_MAX > o->cap) {
        o->cap = o->cap ? o->cap * 2 : (size_t)64 * EMIT_LINE_MAX;
        while (o->len + EMIT_LINE_MAX > o->cap) o->cap *= 2;
        o->buf = xrealloc(o->buf, o->cap);
    }
    if (o->n == o->ncap) {
        o->ncap = o->ncap ? o->ncap * 2 : 64;
        o->off = xrealloc(o->off, (size_t)o->ncap * sizeof *o->off);
        o->fp  = xrealloc(o->fp,  (size_t)o->ncap * sizeof *o->fp);
        o->cc  = xrealloc(o->cc,  (size_t)o->ncap * sizeof *o->cc);
        o->rs  = xrealloc(o->rs,  (size_t)o->ncap * sizeof *o->rs);
        o->ex  = xrealloc(o->ex,  (size_t)o->ncap * sizeof *o->ex);
        o->cp  = xrealloc(o->cp,  (size_t)o->ncap * sizeof *o->cp);
        o->ly  = xrealloc(o->ly,  (size_t)o->ncap * sizeof *o->ly);
        o->sc  = xrealloc(o->sc,  (size_t)o->ncap * sizeof *o->sc);
        o->pk  = xrealloc(o->pk,  (size_t)o->ncap * sizeof *o->pk);
        o->eb  = xrealloc(o->eb,  (size_t)o->ncap * sizeof *o->eb);
        if (bt_breaks())
            o->pkey = xrealloc(o->pkey, (size_t)o->ncap * (EDGE_LEN + 1) * sizeof *o->pkey);
    }
}

/* -- Sideburns (--sideburns K[,F]) ------------------------------------------- *

   An alternative to the extension for the stop-row boards of the backtracker.
   The left band is columns 0..K-1, the right band columns 16-K..15; the open
   centre (rows S+1..15 x columns K..15-K) is left for the dives. Each band has
   three parts:

     lower window  rows 0..F: re-tiled exactly, against the frame, the core
                   beside it and the kept band row F+1 above it;
     middle        rows F+1..S: kept as the backtracker built them (a re-tiling
                   of them is another stop-row board, searched on its own);
     upper window  rows S+1..T: filled (T = 15, --sideburns_top, closes on the
                   top frame; a lower T leaves the band's rows above it open,
                   their pieces in the pool, for the dives).

   One pool serves both bands: every piece on a window cell and every piece off
   the board. Any edge may take any frame cell of the bands and any corner any
   corner cell. A clue cell keeps its piece, and a corner pinned with --BL..--TR
   takes only its piece.

   The four windows are searched on their own and then paired: a band solution
   is a lower re-tiling plus an upper filling with no piece in common, a ticket
   a left plus a right solution with no piece in common, so no piece is used
   twice. A ticket leaves a centre problem (the open cells, the colours around
   them, the pieces left over); every distinct one is written once (its hash is
   the board's fingerprint for the dedup at commit). A board whose two bands
   cannot both be completed writes nothing.

   The upper search takes only the lower pieces some re-tiling gives up (one
   every re-tiling keeps could never be paired), and a memo of the rows above:
   can these tops still close on row 15 if pieces could repeat? Order is fixed
   and a cell tries the piece the board held there first, so the result is a
   function of the board: any thread count writes the same file. --extend_nodes
   bounds the candidates one board tries. */

#define SB_KEPT  0                        /* placed and kept, or the open centre */
#define SB_LOW   1                        /* lower window: re-tiled */
#define SB_UP    2                        /* upper window: filled */
#define SB_OPEN  3                        /* band cells above --sideburns_top: emptied, left open */
#define SB_NONE  0xFFFFu                  /* an empty cell */
#define SB_MAXC  CATALOG_SIZE             /* candidates of one cell, at most */
#define SB_TICKETS_MAX 65536u             /* tickets one board may hold (memory only) */
#define SB_WH_FRAME_MAX 12                /* frame pieces left for the exact DP of sb_wall_holes */
#define SB_WH_NC (NUM_COLORS_TOTAL + 1)   /* its colour slots; the last: no colour (a hole, a run's start) */

static int     g_sb_col[2][PUZZLE_SIDE];  /* a band's columns, from the centre outward */
static int8_t  g_sb_band_of[PUZZLE_SIDE]; /* column -> band (0 left, 1 right), -1 core */
static int16_t g_sb_pin_cell[NUM_PIECES]; /* --BL..--TR: the one cell a piece may take, -1 any */
static bool    g_sb_full_pool = false;    /* E555_SIDEBURNS_FULLPOOL (gate only) */

typedef struct { uint16_t pid; uint8_t rot; uint8_t f[4]; } SbCand;
typedef struct { uint16_t pid; uint8_t rot, cell; } SbPlace;
typedef struct {
    uint64_t used[4];
    uint32_t at;                          /* its first placement in the list's store */
    uint16_t n;
    uint8_t  face[PUZZLE_SIDE];           /* upper: the colour shown to the centre, by row */
    uint8_t  top[PUZZLE_SIDE];            /* upper, T < 15: the colours row T shows up, by band column */
} SbFill;
typedef struct {
    SbFill  *f;  uint32_t n, cap;
    SbPlace *p;  uint32_t np, pcap;
} SbList;
typedef struct { uint64_t used[4]; uint32_t lo, up; } SbSol;
/* An open-addressing table of 64-bit keys, emptied in O(1) by a generation. */
typedef struct { uint64_t *key; uint32_t *gen; uint8_t *val; uint32_t cap, n, cur; } SbHash;

typedef struct SbCtx {
    /* The board. */
    uint32_t pos[NUM_PIECES], rot[NUM_PIECES];   /* the stop-row board as it is written */
    uint16_t at[NUM_PIECES];                     /* cell -> its piece, SB_NONE if empty */
    uint8_t  at_rot[NUM_PIECES];
    uint8_t  cls[NUM_PIECES];                    /* SB_KEPT, SB_LOW or SB_UP */
    int16_t  only[NUM_PIECES];                   /* a pinned corner cell's piece, -1 any */
    uint8_t  face[NUM_PIECES][4];                /* colours shown, LX_EMPTY if empty */
    uint64_t kept[4], pool_all[4], orig[2][4];   /* kept pieces, usable ones, each lower window's */
    int      S;
    uint64_t base;                               /* the board's part of every centre key */
    /* The search in progress. */
    int      band;
    const uint64_t *pool;                        /* the pieces it may place */
    uint64_t used[4];
    uint8_t  cell[NUM_PIECES]; int ncell;        /* the window, in search order */
    uint16_t ppid[NUM_PIECES]; uint8_t prot[NUM_PIECES];
    uint64_t nodes, cap;                         /* cap: the current window's last node */
    bool     cut, cut_any;                       /* the current window, any of the board's */
    int      deep;                               /* the upper window's highest whole row */
    SbCand  *arena; int top;                     /* candidate lists, one per open call */
    SbHash   memo, set;
    SbList   low[2], up[2];
    SbSol   *sol[2]; uint32_t nsol[2], solcap[2];
    /* --sideburns with --incomplete_top: the row the windows are searched to
       (the partials' top row, or 15), where sb_record files a filling, and the
       fillings extended to row 15 with their band solutions. */
    int      T;
    SbList  *rec;
    SbList   up15[2];
    SbSol   *sol15[2]; uint32_t nsol15[2], solcap15[2];
    /* --center_block: the longest run (cells, its pieces), the run that
       completes the rows up to R, the cells done by each row, the complete
       blocks written, and where they go. */
    int      best, needR, rowend[PUZZLE_SIDE];
    uint16_t bpid[NUM_PIECES]; uint8_t brot[NUM_PIECES];
    uint32_t nfull;
    BtNode  *o; BtCtx *bx;
    /* --solid_wall_holes: the frame DP's states, by mask of frame pieces used
       and the colour shown to the next cell of the run (sb_wall_holes). */
    uint8_t  wh_v[2][(1 << SB_WH_FRAME_MAX) * SB_WH_NC];
    uint16_t wh_list[2][1 << SB_WH_FRAME_MAX];
    uint8_t  wh_on[2][1 << SB_WH_FRAME_MAX];
} SbCtx;

/* --sideburns: the twin table of the top-row near-duplicate filter. A stop-row
   board is a twin when an earlier board of the configuration in the table has
   the same band cells (columns 1..K-1, 16-K..15) and differs from it in at most
   one centre cell (K..15-K). Every searched board goes in, tickets or not: a
   twin of a board whose bands failed seldom writes any (measured). Each board
   stands for one key per centre column,
   that cell left out, so two stop rows one centre cell apart share a key. The
   table is lossy and shared by the threads: a key goes to one slot, overwriting
   whatever was there, so old boards fade out; the configuration's hash is in
   every key, so the table is never cleared. Which boards are dropped depends on
   which thread gets there first. */
#define SB_TWIN_BITS 22                   /* 4 M slots, 32 MB */
static uint64_t *g_sb_twin     = NULL;
static uint64_t  g_sb_twin_gen = 0;       /* the configuration (cfg_hash) */

static int sb_twin_keys(const RowChoice *r, uint64_t key[PUZZLE_SIDE]) {
    const int c0 = g_sb_K, c1 = PUZZLE_SIDE - 1 - g_sb_K;
    uint64_t h = splitmix64(g_sb_twin_gen ^ 0x7A1B5ULL ^ (uint64_t)r->rterm << 32);
    for (int c = 1; c <= EDGE_LEN; c++)
        if (c < c0 || c > c1) h = splitmix64(h ^ ((uint64_t)c << 16 | r->ci[c - 1]));
    int n = 0;
    for (int j = c0; j <= c1; j++) {
        uint64_t k = splitmix64(h ^ (uint64_t)j << 40);
        for (int c = c0; c <= c1; c++)
            if (c != j) k = splitmix64(k ^ ((uint64_t)c << 16 | r->ci[c - 1]));
        key[n++] = k ? k : 1;
    }
    return n;
}

static bool sb_twin_seen(const uint64_t *key, int n) {
    for (int i = 0; i < n; i++)
        if (__atomic_load_n(&g_sb_twin[key[i] >> (64 - SB_TWIN_BITS)], __ATOMIC_RELAXED) == key[i])
            return true;
    return false;
}

static void sb_twin_put(const uint64_t *key, int n) {
    for (int i = 0; i < n; i++)
        __atomic_store_n(&g_sb_twin[key[i] >> (64 - SB_TWIN_BITS)], key[i], __ATOMIC_RELAXED);
}

static void wh_ring_init(void);

static void sb_init(void) {
    for (int c = 0; c < PUZZLE_SIDE; c++)
        g_sb_band_of[c] = (int8_t)(c < g_sb_K ? 0 : c >= PUZZLE_SIDE - g_sb_K ? 1 : -1);
    for (int k = 0; k < g_sb_K; k++) {
        g_sb_col[0][k] = g_sb_K - 1 - k;
        g_sb_col[1][k] = PUZZLE_SIDE - g_sb_K + k;
    }
    static const int corner_cell[4] = { 0, PUZZLE_SIDE - 1, NUM_PIECES - PUZZLE_SIDE, NUM_PIECES - 1 };
    for (int p = 0; p < NUM_PIECES; p++) g_sb_pin_cell[p] = -1;
    for (int j = 0; j < 4; j++)
        if (g_fixed_corner_pid[j] >= 0 && g_fixed_corner_pid[j] < NUM_PIECES)
            g_sb_pin_cell[g_fixed_corner_pid[j]] = (int16_t)corner_cell[j];
    const char *fp = getenv("E555_SIDEBURNS_FULLPOOL");
    g_sb_full_pool = fp && *fp && strcmp(fp, "0") != 0;
    wh_ring_init();
    if (g_sb_K && g_top_dedup) {
        g_sb_twin = calloc((size_t)1 << SB_TWIN_BITS, sizeof *g_sb_twin);
        if (!g_sb_twin) fatal("out of memory");
    }
}

static SbCtx *sb_new(void) {
    SbCtx *e = xmalloc(sizeof *e);
    memset(e, 0, sizeof *e);
    e->arena = xmalloc((size_t)NUM_PIECES * SB_MAXC * sizeof *e->arena);
    return e;
}

static void sbh_reset(SbHash *h) {
    h->n = 0;
    if (++h->cur == 0) {
        if (h->gen) memset(h->gen, 0, (size_t)h->cap * sizeof *h->gen);
        h->cur = 1;
    }
}

static bool sbh_get(const SbHash *h, uint64_t k, uint8_t *val) {
    if (!h->cap) return false;
    for (uint32_t i = (uint32_t)splitmix64(k) & (h->cap - 1); h->gen[i] == h->cur;
         i = (i + 1) & (h->cap - 1))
        if (h->key[i] == k) { *val = h->val[i]; return true; }
    return false;
}

/* Insert k with val; returns false (and leaves the value) when k is there. */
static bool sbh_put(SbHash *h, uint64_t k, uint8_t val) {
    if (2 * (h->n + 1) > h->cap) {           /* grow, keeping this generation's keys */
        const uint32_t oc = h->cap, nc = oc ? 2 * oc : 4096;
        uint64_t *ok = h->key; uint32_t *og = h->gen; uint8_t *ov = h->val;
        h->key = xmalloc((size_t)nc * sizeof *h->key);
        h->gen = calloc(nc, sizeof *h->gen);
        h->val = xmalloc(nc);
        if (!h->gen) fatal("out of memory");
        h->cap = nc; h->n = 0;
        for (uint32_t i = 0; i < oc; i++)
            if (og[i] == h->cur) (void)sbh_put(h, ok[i], ov[i]);
        free(ok); free(og); free(ov);
    }
    uint32_t i = (uint32_t)splitmix64(k) & (h->cap - 1);
    for (; h->gen[i] == h->cur; i = (i + 1) & (h->cap - 1))
        if (h->key[i] == k) return false;
    h->gen[i] = h->cur; h->key[i] = k; h->val[i] = val; h->n++;
    return true;
}

/* The colours cell x must show: its placed neighbours', the frame's (0). */
static inline void sb_need(const SbCtx *e, int x, uint8_t need[4]) {
    const int r = x / PUZZLE_SIDE, c = x % PUZZLE_SIDE;
    need[0] = r == PUZZLE_SIDE - 1 ? 0 : e->face[x + PUZZLE_SIDE][2];
    need[1] = c == PUZZLE_SIDE - 1 ? 0 : e->face[x + 1][3];
    need[2] = r == 0 ? 0 : e->face[x - PUZZLE_SIDE][0];
    need[3] = c == 0 ? 0 : e->face[x - 1][1];
}

/* The pieces cell x may take, in a fixed order: every orientation of the
   cell's kind (corner, edge, inner) showing each colour `need` asks for, in
   the pool, unused by the path when use_test, and fitting the corner pins. */
static int sb_cands(const SbCtx *e, int x, const uint8_t need[4], SbCand *out, bool use_test) {
    int n = 0;
#define SB_TRY(PID, ROT, F) do {                                                   \
        const uint16_t pid_ = (uint16_t)(PID);                                     \
        const uint8_t *f_ = (F);                                                   \
        bool ok_ = used_test(e->pool, pid_) && !(use_test && used_test(e->used, pid_)); \
        for (int s_ = 0; s_ < 4 && ok_; s_++) ok_ = need[s_] == LX_EMPTY || need[s_] == f_[s_]; \
        if (ok_ && e->only[x] >= 0) ok_ = pid_ == (uint16_t)e->only[x];          \
        if (ok_ && g_sb_pin_cell[pid_] >= 0) ok_ = g_sb_pin_cell[pid_] == x;      \
        if (ok_) { out[n].pid = pid_; out[n].rot = (uint8_t)(ROT); memcpy(out[n].f, f_, 4); n++; } \
    } while (0)
#define SB_TRY_CAT(CI) do {                                                        \
        const Oriented *o_ = &g_cat[(CI)];                                         \
        const uint8_t g_[4] = { o_->top, o_->right, o_->bottom, o_->left };        \
        SB_TRY(o_->piece_id, o_->rotation, g_);                                    \
    } while (0)
    const int kind = g_lx_kind[x];
    if (kind >= LX_CORNER) {
        const int j = kind - LX_CORNER;
        for (int k = 0; k < g_lx_corner_n[j]; k++)
            SB_TRY(g_lx_corner[j][k].pid, g_lx_corner[j][k].rot, g_lx_corner[j][k].f);
    } else if (kind >= LX_EDGE) {
        const int s = kind - LX_EDGE;
        for (int k = 0; k < g_lx_edge_n[s]; k++)
            SB_TRY(g_lx_edge[s][k].pid, g_lx_edge[s][k].rot, g_lx_edge[s][k].f);
    } else if (need[3] != LX_EMPTY && need[2] != LX_EMPTY) {
        for (int k = 0; k < g_lb_count[need[3]][need[2]]; k++) SB_TRY_CAT(g_lb_bucket[need[3]][need[2]][k]);
    } else if (need[1] != LX_EMPTY && need[2] != LX_EMPTY) {
        for (int k = 0; k < g_rb_count[need[1]][need[2]]; k++) SB_TRY_CAT(g_rb_bucket[need[1]][need[2]][k]);
    } else if (need[2] != LX_EMPTY) {
        for (int L = COLOR_MIN; L <= COLOR_MAX; L++)
            for (int k = 0; k < g_lb_count[L][need[2]]; k++) SB_TRY_CAT(g_lb_bucket[L][need[2]][k]);
    } else {
        for (int i = 0; i < g_cat_count; i++) SB_TRY_CAT(i);
    }
#undef SB_TRY_CAT
#undef SB_TRY
    return n;
}

/* The piece the board held on cell x goes first, the others keep their order. */
static void sb_orig_first(const SbCtx *e, int x, SbCand *c, int n) {
    if (e->at[x] == SB_NONE) return;
    for (int i = 1; i < n; i++)
        if (c[i].pid == e->at[x] && c[i].rot == e->at_rot[x]) {
            const SbCand t = c[i];
            memmove(c + 1, c, (size_t)i * sizeof *c);
            c[0] = t;
            return;
        }
}

static bool sb_live(SbCtx *e, int r);

/* Fill band cell k (and on) of row r with pool pieces, which may repeat, and
   ask whether the rows above can still close. Pinned cells keep their piece. */
static bool sb_live_row(SbCtx *e, int r, int k) {
    if (k == g_sb_K) return sb_live(e, r);
    const int x = r * PUZZLE_SIDE + g_sb_col[e->band][k];
    if (e->face[x][0] != LX_EMPTY) return sb_live_row(e, r, k + 1);
    uint8_t need[4];
    sb_need(e, x, need);
    const int base = e->top;
    e->top += SB_MAXC;
    const int n = sb_cands(e, x, need, e->arena + base, false);
    bool ok = false;
    for (int i = 0; i < n && !ok; i++) {
        if (++e->nodes > e->cap) { e->cut = true; break; }
        memcpy(e->face[x], e->arena[base + i].f, 4);
        ok = sb_live_row(e, r, k + 1);
        memset(e->face[x], LX_EMPTY, 4);
    }
    e->top = base;
    return ok || e->cut;
}

/* Can the band, whose row r shows the tops now in face[], still be filled up
   to row T (closing on the frame when T = 15) with pool pieces that may repeat? A necessary condition, memoised per
   board and pool. Out of budget it answers yes (and the search stops). */
static bool sb_live(SbCtx *e, int r) {
    if (r >= e->T) return true;
    uint64_t key = (uint64_t)e->T << 48 | (uint64_t)e->band << 44 | (uint64_t)r << 40;
    for (int k = 0; k < g_sb_K; k++)
        key |= (uint64_t)(e->face[r * PUZZLE_SIDE + g_sb_col[e->band][k]][0] & 31u) << (5 * k);
    uint8_t v;
    if (sbh_get(&e->memo, key, &v)) return v != 0;
    const bool live = sb_live_row(e, r + 1, 0);
    if (e->cut) return true;
    (void)sbh_put(&e->memo, key, live);
    return live;
}

/* A complete window: keep it unless one with the same pieces (and, above the
   stop row, the same colours toward the centre) is kept already. */
static void sb_record(SbCtx *e, bool upper) {
    SbList *L = upper ? e->rec : &e->low[e->band];
    uint8_t face[PUZZLE_SIDE] = { 0 }, top[PUZZLE_SIDE] = { 0 };
    uint64_t h = 0x51DEB0A2D5ULL;
    for (int k = 0; k < 4; k++) h = splitmix64(h ^ e->used[k]);
    if (upper) {
        const int c = g_sb_col[e->band][0], side = e->band ? 3 : 1;
        for (int r = e->S + 1; r <= e->T; r++) {
            face[r] = e->face[r * PUZZLE_SIDE + c][side];
            h = splitmix64(h ^ ((uint64_t)r << 8 | face[r]));
        }
        if (e->T < PUZZLE_SIDE - 1)
            for (int k = 0; k < g_sb_K; k++) {
                top[k] = e->face[e->T * PUZZLE_SIDE + g_sb_col[e->band][k]][0];
                h = splitmix64(h ^ ((uint64_t)(k + 1) << 16 | top[k]));
            }
    }
    if (!sbh_put(&e->set, h, 1)) return;
    if (L->n == L->cap) {
        L->cap = L->cap ? 2 * L->cap : 64;
        L->f = xrealloc(L->f, (size_t)L->cap * sizeof *L->f);
    }
    if (L->np + (uint32_t)e->ncell > L->pcap) {
        while (L->np + (uint32_t)e->ncell > L->pcap) L->pcap = L->pcap ? 2 * L->pcap : 1024;
        L->p = xrealloc(L->p, (size_t)L->pcap * sizeof *L->p);
    }
    SbFill *f = &L->f[L->n++];
    memcpy(f->used, e->used, sizeof f->used);
    memcpy(f->face, face, sizeof f->face);
    memcpy(f->top, top, sizeof f->top);
    f->at = L->np; f->n = (uint16_t)e->ncell;
    for (int d = 0; d < e->ncell; d++)
        L->p[L->np++] = (SbPlace){ e->ppid[d], e->prot[d], e->cell[d] };
}

/* Fill the window's cells d.. in order. Above the stop row, a completed row
   must still be able to close (sb_live). */
static void sb_dfs(SbCtx *e, int d, bool upper) {
    if (e->cut) return;
    if (upper && d > 0) {
        const int r = e->cell[d - 1] / PUZZLE_SIDE;
        if (d == e->ncell || e->cell[d] / PUZZLE_SIDE != r) {
            if (r > e->deep) e->deep = r;
            if (!sb_live(e, r)) return;
        }
    }
    if (d == e->ncell) { sb_record(e, upper); return; }
    const int x = e->cell[d];
    uint8_t need[4];
    sb_need(e, x, need);
    const int base = e->top;
    e->top += SB_MAXC;
    const int n = sb_cands(e, x, need, e->arena + base, true);
    sb_orig_first(e, x, e->arena + base, n);
    for (int i = 0; i < n; i++) {
        if (++e->nodes > e->cap) { e->cut = true; break; }
        const SbCand *c = &e->arena[base + i];
        used_set(e->used, c->pid);
        memcpy(e->face[x], c->f, 4);
        e->ppid[d] = c->pid; e->prot[d] = c->rot;
        sb_dfs(e, d + 1, upper);
        memset(e->face[x], LX_EMPTY, 4);
        used_clear(e->used, c->pid);
        if (e->cut) break;
    }
    e->top = base;
}

/* Every filling of band b's lower (rows 0..F) or upper (rows S+1..T) window,
   rows bottom-up, each row from the centre outward. */
static void sb_window(SbCtx *e, int b, bool upper) {
    e->band = b;
    e->ncell = 0;
    const int r0 = upper ? e->S + 1 : 0, r1 = upper ? e->T : g_sb_F;
    for (int r = r0; r <= r1; r++)
        for (int k = 0; k < g_sb_K; k++) {
            const int x = r * PUZZLE_SIDE + g_sb_col[b][k];
            if (e->cls[x] == (upper ? SB_UP : SB_LOW)) e->cell[e->ncell++] = (uint8_t)x;
        }
    SbList *L = upper ? &e->up[b] : &e->low[b];
    L->n = 0; L->np = 0;
    if (upper) e->rec = L;
    sbh_reset(&e->set);
    memset(e->used, 0, sizeof e->used);
    sb_dfs(e, 0, upper);
}

/* Open the next of the board's window searches, `left` of them still to run:
   it may use an even share of the --extend_nodes the board has left, so that a
   window too big to enumerate does not starve the ones after it. */
static void sb_budget(SbCtx *e, int left) {
    e->cut_any |= e->cut;
    e->cut = false;
    const uint64_t cap = ext_cap();
    if (cap == UINT64_MAX) { e->cap = cap; return; }
    const uint64_t rest = e->nodes < cap ? cap - e->nodes : 0;
    e->cap = e->nodes + rest / (uint64_t)left;
}

/* Lay the stop-row board out: what each cell holds, which cells are freed,
   the colours the kept cells show, the pool. */
static void sb_setup(SbCtx *e, const RowChoice rows[EDGE_LEN], int stop, int orient) {
    board_arrays(rows, stop, ROWMASK_FULL, orient, NULL, e->pos, e->rot);
    e->S = stop;
    for (int x = 0; x < NUM_PIECES; x++) {
        e->at[x] = SB_NONE; e->at_rot[x] = 0; e->only[x] = -1;
        const int r = x / PUZZLE_SIDE, b = g_sb_band_of[x % PUZZLE_SIDE];
        e->cls[x] = (uint8_t)(b < 0 ? SB_KEPT : r <= g_sb_F ? SB_LOW : r <= stop ? SB_KEPT
                              : r <= g_sb_T || g_incomplete_top ? SB_UP : SB_OPEN);
    }
    for (int p = 0; p < NUM_PIECES; p++)
        if (e->pos[p] < NUM_PIECES) { e->at[e->pos[p]] = (uint16_t)p; e->at_rot[e->pos[p]] = (uint8_t)e->rot[p]; }
    /* A clue cell keeps its clue. */
    if (orient >= 0)
        for (int k = 0; k < CLUE_N; k++) {
            if (!clue_on(k)) continue;
            const ClueCell *cc = &g_clue[orient][k];
            const int x = cc->row * PUZZLE_SIDE + cc->col;
            if (e->cls[x] == SB_KEPT) continue;
            e->cls[x] = SB_KEPT;
            if (e->at[x] == SB_NONE && e->pos[cc->piece] >= NUM_PIECES) {
                e->at[x] = cc->piece; e->at_rot[x] = cc->spin;
                e->pos[cc->piece] = (uint32_t)x; e->rot[cc->piece] = cc->spin;
            }
        }
    /* A pinned corner on its cell stays; an open pinned cell takes only its piece. */
    for (int p = 0; p < NUM_PIECES; p++) {
        const int x = g_sb_pin_cell[p];
        if (x < 0 || e->cls[x] == SB_KEPT) continue;
        if (e->at[x] == p) e->cls[x] = SB_KEPT; else e->only[x] = (int16_t)p;
    }
    memset(e->kept, 0, sizeof e->kept);
    memset(e->orig, 0, sizeof e->orig);
    for (int x = 0; x < NUM_PIECES; x++) {
        const bool fixed = e->cls[x] == SB_KEPT && e->at[x] != SB_NONE;
        for (int d = 0; d < 4; d++)
            e->face[x][d] = fixed ? (uint8_t)seed_side(e->at[x], e->at_rot[x], d) : LX_EMPTY;
        if (fixed) used_set(e->kept, e->at[x]);
        if (e->cls[x] == SB_LOW && e->at[x] != SB_NONE)
            used_set(e->orig[g_sb_band_of[x % PUZZLE_SIDE]], e->at[x]);
    }
    /* Usable: every piece not kept; never a clue piece, which belongs on its cell. */
    for (int k = 0; k < 4; k++) e->pool_all[k] = ~e->kept[k];
    for (int k = 0; k < CLUE_N; k++)
        if (clue_on(k))
            for (int o = 0; o < 4; o++) used_clear(e->pool_all, g_clue[o][k].piece);
    /* Not the clue orientation: a centre clue above the stop row is not on the
       board, and two orientations may leave the same board, one problem. */
    uint64_t h = splitmix64(0xB0A2D51DEULL ^ (uint64_t)g_sb_K << 8 ^ (uint64_t)stop << 16);
    for (int c = g_sb_K; c < PUZZLE_SIDE - g_sb_K; c++)
        h = splitmix64(h ^ e->face[stop * PUZZLE_SIDE + c][0]);
    e->base = h;
}

static inline bool sb_disjoint(const uint64_t a[4], const uint64_t b[4]) {
    return !((a[0] & b[0]) | (a[1] & b[1]) | (a[2] & b[2]) | (a[3] & b[3]));
}

/* Band b's solutions: a lower re-tiling and an upper filling, no piece shared;
   full: the upper fillings carried on to row 15 (--incomplete_top). */
static void sb_pair_band(SbCtx *e, int b, bool full) {
    SbSol **sol = full ? &e->sol15[b] : &e->sol[b];
    uint32_t *ns = full ? &e->nsol15[b] : &e->nsol[b], *cap = full ? &e->solcap15[b] : &e->solcap[b];
    *ns = 0;
    const SbList *lo = &e->low[b], *up = full ? &e->up15[b] : &e->up[b];
    for (uint32_t i = 0; i < lo->n; i++)
        for (uint32_t j = 0; j < up->n; j++) {
            if (!sb_disjoint(lo->f[i].used, up->f[j].used)) continue;
            if (*ns == *cap) {
                *cap = *cap ? 2 * *cap : 64;
                *sol = xrealloc(*sol, (size_t)*cap * sizeof **sol);
            }
            SbSol *s = &(*sol)[(*ns)++];
            for (int k = 0; k < 4; k++) s->used[k] = lo->f[i].used[k] | up->f[j].used[k];
            s->lo = i; s->up = j;
        }
}

/* --incomplete_top: every filling of band b's upper window, which stops at the
   partials' row T, carried on to row 15 (into up15[b]), from the same pool. */
static void sb_extend(SbCtx *e, int b) {
    const SbList *U = &e->up[b];
    SbList *L = &e->up15[b];
    L->n = 0; L->np = 0;
    sbh_reset(&e->set);
    uint8_t above[NUM_PIECES]; int na = 0;
    for (int r = e->T + 1; r < PUZZLE_SIDE; r++)
        for (int k = 0; k < g_sb_K; k++) {
            const int x = r * PUZZLE_SIDE + g_sb_col[b][k];
            if (e->cls[x] == SB_UP) above[na++] = (uint8_t)x;
        }
    const int T = e->T;
    e->T = PUZZLE_SIDE - 1; e->rec = L;
    for (uint32_t i = 0; i < U->n && !e->cut; i++) {
        const SbFill *f = &U->f[i];
        e->ncell = 0;
        for (uint32_t j = 0; j < f->n; j++) {
            const SbPlace *p = &U->p[f->at + j];
            for (int d = 0; d < 4; d++) e->face[p->cell][d] = (uint8_t)seed_side(p->pid, p->rot, d);
            e->cell[e->ncell] = p->cell; e->ppid[e->ncell] = p->pid; e->prot[e->ncell] = p->rot;
            e->ncell++;
        }
        const int d0 = e->ncell;
        for (int k = 0; k < na; k++) e->cell[e->ncell++] = above[k];
        memcpy(e->used, f->used, sizeof e->used);
        sb_dfs(e, d0, true);
        for (int d = 0; d < d0; d++) memset(e->face[e->cell[d]], LX_EMPTY, 4);
    }
    e->T = T; e->rec = &e->up[b];
}

/* --solid_wall_holes: the holes a ticket must keep, counted from the walls of
   its open cells. An open inner cell takes only a leftover inner piece that
   matches its placed neighbours, so a maximum matching of the open inner cells
   to such pieces leaves the rest empty. On the frame, a DP along each run of
   open frame cells (the leftover frame pieces as a bitmask) also makes
   neighbouring frame pieces match. The two kinds share no piece, so their
   holes add up. A ticket with 3 or more seldom reaches --solid_min (5.10).
   Returns the holes, or cap when they reach it: the DP drops every state that
   has skipped too many cells, which leaves few (chains of matched edges). */
static int g_wh_ring[4 * (PUZZLE_SIDE - 1)];   /* the frame cells, once round */

static void wh_ring_init(void) {
    int n = 0;
    for (int c = 0; c < PUZZLE_SIDE; c++) g_wh_ring[n++] = c;
    for (int r = 1; r < PUZZLE_SIDE; r++) g_wh_ring[n++] = r * PUZZLE_SIDE + PUZZLE_SIDE - 1;
    for (int c = PUZZLE_SIDE - 2; c >= 0; c--) g_wh_ring[n++] = (PUZZLE_SIDE - 1) * PUZZLE_SIDE + c;
    for (int r = PUZZLE_SIDE - 2; r >= 1; r--) g_wh_ring[n++] = r * PUZZLE_SIDE;
}

static bool wh_aug(int c, uint64_t (*adj)[4], int16_t *owner, uint64_t seen[4]) {
    for (int k = 0; k < 4; k++)
        for (uint64_t m = adj[c][k] & ~seen[k]; m; m &= m - 1) {
            const int b = __builtin_ctzll(m), p = k * 64 + b;
            seen[k] |= 1ULL << b;
            if (owner[p] < 0 || wh_aug(owner[p], adj, owner, seen)) { owner[p] = (int16_t)c; return true; }
        }
    return false;
}

static int wh_match(int n, uint64_t (*adj)[4]) {
    int16_t owner[NUM_PIECES];
    for (int p = 0; p < NUM_PIECES; p++) owner[p] = -1;
    int m = 0;
    for (int c = 0; c < n; c++) { uint64_t seen[4] = { 0, 0, 0, 0 }; m += wh_aug(c, adj, owner, seen); }
    return m;
}

static inline int wh_zeros(int p) {
    return (g_seed_top[p] == 0) + (g_seed_right[p] == 0) + (g_seed_bottom[p] == 0) + (g_seed_left[p] == 0);
}

/* A spin of piece p showing every colour `need` asks for, or -1. */
static int wh_rot(int p, const uint8_t need[4]) {
    for (int s = 0; s < 4; s++) {
        int d = 0;
        while (d < 4 && (need[d] == LX_EMPTY || seed_side((uint32_t)p, (uint32_t)s, d) == need[d])) d++;
        if (d == 4) return s;
    }
    return -1;
}

static inline int wh_side(int x, int y) {
    return y == x + PUZZLE_SIDE ? 0 : y == x + 1 ? 1 : y == x - PUZZLE_SIDE ? 2 : 3;
}

static inline void wh_put(uint8_t *v, uint16_t *list, uint8_t *on, int *n, int mask, int c, int val) {
    uint8_t *row = v + (size_t)mask * SB_WH_NC;
    if (!on[mask]) { on[mask] = 1; list[(*n)++] = (uint16_t)mask; memset(row, 0xFF, SB_WH_NC); }
    if (row[c] == 0xFF || row[c] < val) row[c] = (uint8_t)val;
}

static int sb_wall_holes(SbCtx *e, const uint32_t pos[NUM_PIECES], const uint32_t rot[NUM_PIECES], int cap) {
    uint16_t at[NUM_PIECES];
    uint8_t  ar[NUM_PIECES], need[NUM_PIECES][4];
    for (int x = 0; x < NUM_PIECES; x++) at[x] = SB_NONE;
    int ip[NUM_PIECES], fp[NUM_PIECES], ni = 0, nf = 0;
    for (int p = 0; p < NUM_PIECES; p++) {
        if (pos[p] < NUM_PIECES) { at[pos[p]] = (uint16_t)p; ar[pos[p]] = (uint8_t)rot[p]; }
        else if (wh_zeros(p)) fp[nf++] = p;
        else ip[ni++] = p;
    }
    bool fopen[NUM_PIECES] = { false };
    uint64_t adj[NUM_PIECES][4];
    int n = 0, nfc = 0;
    for (int x = 0; x < NUM_PIECES; x++) {
        if (at[x] != SB_NONE) continue;
        const int r = x / PUZZLE_SIDE, c = x % PUZZLE_SIDE;
        const int y[4] = { r < PUZZLE_SIDE - 1 ? x + PUZZLE_SIDE : -1, c < PUZZLE_SIDE - 1 ? x + 1 : -1,
                           r > 0 ? x - PUZZLE_SIDE : -1, c > 0 ? x - 1 : -1 };
        for (int d = 0; d < 4; d++)
            need[x][d] = y[d] < 0 ? 0 : at[y[d]] == SB_NONE ? LX_EMPTY
                       : (uint8_t)seed_side(at[y[d]], ar[y[d]], (d + 2) & 3);
        if (g_lx_kind[x] != LX_INNER) { fopen[x] = true; nfc++; continue; }
        memset(adj[n], 0, sizeof adj[n]);
        for (int i = 0; i < ni; i++)
            if (wh_rot(ip[i], need[x]) >= 0) adj[n][ip[i] >> 6] |= 1ULL << (ip[i] & 63);
        n++;
    }
    const int holes = n - wh_match(n, adj);
    if (holes >= cap || !nfc) return holes < cap ? holes : cap;
    const int R = 4 * (PUZZLE_SIDE - 1);
    int start = -1;
    for (int i = 0; i < R && start < 0; i++) if (!fopen[g_wh_ring[i]]) start = i;
    if (nf > SB_WH_FRAME_MAX || start < 0) {      /* a matching, as for the inner cells */
        n = 0;
        for (int x = 0; x < NUM_PIECES; x++) {
            if (!fopen[x]) continue;
            const int want = g_lx_kind[x] >= LX_CORNER ? 2 : 1;
            memset(adj[n], 0, sizeof adj[n]);
            for (int i = 0; i < nf; i++)
                if (wh_zeros(fp[i]) == want && wh_rot(fp[i], need[x]) >= 0)
                    adj[n][fp[i] >> 6] |= 1ULL << (fp[i] & 63);
            n++;
        }
        const int h = holes + n - wh_match(n, adj);
        return h < cap ? h : cap;
    }
    const int NONE = SB_WH_NC - 1;
    uint8_t *cv = e->wh_v[0], *nv = e->wh_v[1], *con = e->wh_on[0], *non = e->wh_on[1];
    uint16_t *cl = e->wh_list[0], *nl = e->wh_list[1];
    memset(con, 0, (size_t)1 << nf);
    memset(non, 0, (size_t)1 << nf);
    int cn = 0;
    wh_put(cv, cl, con, &cn, 0, NONE, 0);
    int prev = -1;                                /* the previous ring cell, when it is open */
    int floor = holes + 1 - cap;                  /* fewest pieces placed so far below the cap */
    for (int k = 0; k < R; k++) {
        const int x = g_wh_ring[(start + k) % R];
        if (!fopen[x]) { prev = -1; continue; }
        floor++;
        const int y = g_wh_ring[(start + k + 1) % R];
        const int dn = k + 1 < R && fopen[y] ? wh_side(x, y) : -1;
        const int dp = prev >= 0 ? wh_side(x, prev) : -1;
        const int want = g_lx_kind[x] >= LX_CORNER ? 2 : 1;
        int rt[SB_WH_FRAME_MAX];
        for (int i = 0; i < nf; i++) rt[i] = wh_zeros(fp[i]) == want ? wh_rot(fp[i], need[x]) : -1;
        int nn = 0;
        for (int a = 0; a < cn; a++) {
            const int mask = cl[a];
            for (int c = 0; c < SB_WH_NC; c++) {
                const int v = cv[(size_t)mask * SB_WH_NC + c];
                if (v == 0xFF) continue;
                if (v >= floor) wh_put(nv, nl, non, &nn, mask, NONE, v);   /* x stays empty */
                if (v + 1 < floor) continue;
                for (int i = 0; i < nf; i++) {
                    if ((mask >> i & 1) || rt[i] < 0) continue;
                    if (c != NONE && seed_side((uint32_t)fp[i], (uint32_t)rt[i], dp) != c) continue;
                    wh_put(nv, nl, non, &nn, mask | 1 << i,
                           dn >= 0 ? seed_side((uint32_t)fp[i], (uint32_t)rt[i], dn) : NONE, v + 1);
                }
            }
        }
        for (int a = 0; a < cn; a++) con[cl[a]] = 0;
        uint8_t *t8 = cv; cv = nv; nv = t8;
        t8 = con; con = non; non = t8;
        uint16_t *t16 = cl; cl = nl; nl = t16;
        cn = nn;
        prev = x;
    }
    if (!cn) return cap;
    int best = 0;
    for (int a = 0; a < cn; a++)
        for (int c = 0; c < SB_WH_NC; c++) {
            const int v = cv[(size_t)cl[a] * SB_WH_NC + c];
            if (v != 0xFF && v > best) best = v;
        }
    return holes + nfc - best;
}

/* The centre problem a ticket leaves: the stop row under it, the colours the
   two bands show it (and, when they stop at row T < 15, show the open rows
   above them), and which pieces are left (those not on the board). full: the
   bands go to row 15 (up15), else to --sideburns_top. */
static uint64_t sb_centre_key(const SbCtx *e, const SbSol *a, const SbSol *b, bool full) {
    const SbList *U = full ? e->up15 : e->up;
    const int T = full ? PUZZLE_SIDE - 1 : g_sb_T;
    uint64_t h = e->base;
    for (int k = 0; k < 4; k++) h = splitmix64(h ^ (e->kept[k] | a->used[k] | b->used[k]));
    const SbFill *fa = &U[0].f[a->up], *fb = &U[1].f[b->up];
    for (int r = e->S + 1; r < PUZZLE_SIDE; r++)
        h = splitmix64(h ^ ((uint64_t)r << 16 | (uint64_t)fa->face[r] << 8 | fb->face[r]));
    if (T < PUZZLE_SIDE - 1)                     /* the open band rows rest on row T */
        for (int k = 0; k < g_sb_K; k++)
            h = splitmix64(h ^ ((uint64_t)(k + 1) << 24 | (uint64_t)fa->top[k] << 8 | fb->top[k]));
    return h ? h : 1;
}

/* One board of --sideburns or --center_block into the job's output: for the
   completions file, or (partial) for the partials (PART_TOP). */
static void alt_push(BtNode *o, BtCtx *x, const uint32_t pos[NUM_PIECES], const uint32_t rot[NUM_PIECES],
                     uint64_t key, bool partial, uint8_t cc) {
    uint8_t rs = 0;
    if (g_top_n) {
        uint64_t u[4] = { 0, 0, 0, 0 };
        for (int p = 0; p < NUM_PIECES; p++) if (pos[p] < NUM_PIECES) used_set(u, (uint16_t)p);
        rs = (uint8_t)top_free(u);
    }
    bt_out_grow(o);
    o->off[o->n] = o->len;
    o->fp[o->n]  = key;
    o->cc[o->n]  = cc;
    o->rs[o->n]  = rs;
    o->ex[o->n]  = 0;
    o->cp[o->n]  = 0;
    o->ly[o->n]  = 0;
    o->pk[o->n]  = partial ? 2 : 0;
    o->eb[o->n]  = 0;
    o->len += (size_t)prepare_slot(pos, rot, o->buf + o->len, &o->sc[o->n]);
    o->n++;
    x->kept++;
}

/* Write one ticket into the job's output: the stop-row board with both bands
   as the ticket fills them. Under --solid a ticket with --solid_wall_holes
   forced holes or more is cut instead (returns false). */
static bool sb_emit(BtNode *o, BtCtx *x, SbCtx *e, const SbSol *s[2], uint64_t key,
                    bool full, bool partial, SbStats *st) {
    uint32_t pos[NUM_PIECES], rot[NUM_PIECES];
    memcpy(pos, e->pos, sizeof pos);
    memcpy(rot, e->rot, sizeof rot);
    for (int c = 0; c < NUM_PIECES; c++)
        if (e->cls[c] != SB_KEPT && e->at[c] != SB_NONE) pos[e->at[c]] = 999;
    for (int b = 0; b < 2; b++) {
        const SbList *L[2] = { &e->low[b], full ? &e->up15[b] : &e->up[b] };
        const uint32_t idx[2] = { s[b]->lo, s[b]->up };
        for (int w = 0; w < 2; w++) {
            const SbFill *f = &L[w]->f[idx[w]];
            for (uint32_t i = 0; i < f->n; i++) {
                const SbPlace *p = &L[w]->p[f->at + i];
                pos[p->pid] = p->cell; rot[p->pid] = p->rot;
            }
        }
    }
    if (g_solid && g_solid_wall) {
        const int h = sb_wall_holes(e, pos, rot, g_solid_wall > 3 ? g_solid_wall : 3);
        st->wh[h < 3 ? h : 3]++;
        if (h >= g_solid_wall) { st->wall++; return false; }
    }
    alt_push(o, x, pos, rot, key, partial, 0);
    return true;
}

/* The tickets: a left and a right solution sharing no piece, each centre
   problem once; returns how many were found (--solid_wall_holes cuts included). */
static uint32_t sb_tickets(BtNode *o, BtCtx *x, SbCtx *e, bool full, bool partial, SbStats *st) {
    const SbSol *L = full ? e->sol15[0] : e->sol[0], *R = full ? e->sol15[1] : e->sol[1];
    const uint32_t nl = full ? e->nsol15[0] : e->nsol[0], nr = full ? e->nsol15[1] : e->nsol[1];
    sbh_reset(&e->set);
    uint32_t found = 0, written = 0;
    for (uint32_t i = 0; i < nl; i++)
        for (uint32_t j = 0; j < nr; j++) {
            const SbSol *s[2] = { &L[i], &R[j] };
            if (!sb_disjoint(s[0]->used, s[1]->used)) continue;
            const uint64_t key = sb_centre_key(e, s[0], s[1], full);
            if (!sbh_put(&e->set, key, 1)) continue;
            if (written == SB_TICKETS_MAX) { st->ceiling++; return found; }
            found++;
            if (sb_emit(o, x, e, s, key, full, partial, st)) written++;
        }
    return found;
}

/* --sideburns for one stop-row board: search, pair, write its tickets. Under
   --incomplete_top the upper windows stop at row T (the partials' row) and
   their fillings are then carried on to row 15: a board with a ticket to row
   15 writes those, one without writes its tickets to row T to the partials. */
static void sb_board(BtNode *o, BtCtx *x, int stop) {
    const double t0 = omp_get_wtime();
    if (!x->sb) x->sb = sb_new();
    SbCtx *e = x->sb;
    SbStats *st = &x->sbs;
    const BeamEntry *t = &x->lvl[stop];
    sb_setup(e, x->rows, stop, ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) : -1);
    e->nodes = 0; e->cap = ext_cap(); e->cut = e->cut_any = false; e->top = 0;
    e->T = g_sb_T;
    st->boards++;
    /* Can each band's top close at all, every usable piece repeating? */
    sbh_reset(&e->memo);
    e->pool = e->pool_all;
    bool alive = true;
    for (int b = 0; b < 2; b++) {
        e->band = b;
        if (!sb_live(e, stop)) { st->dead[b]++; alive = false; }
    }
    if (!alive) { st->dropped++; goto done; }
    /* Every re-tiling of each lower window, from the whole pool. */
    for (int b = 0; b < 2; b++) { sb_budget(e, 4 - b); sb_window(e, b, false); }
    /* The upper windows take only the lower pieces some re-tiling gives up. */
    uint64_t pool_up[4];
    memcpy(pool_up, e->pool_all, sizeof pool_up);
    uint32_t released = 0;
    for (int b = 0; b < 2; b++) {
        uint64_t keep[4] = { ~0ULL, ~0ULL, ~0ULL, ~0ULL };
        for (uint32_t i = 0; i < e->low[b].n; i++)
            for (int k = 0; k < 4; k++) keep[k] &= e->low[b].f[i].used[k];
        for (int k = 0; k < 4; k++) {
            released += (uint32_t)__builtin_popcountll(e->orig[b][k] & ~keep[k]);
            if (!g_sb_full_pool) pool_up[k] &= ~(e->orig[b][k] & keep[k]);
        }
    }
    st->refills += e->low[0].n + e->low[1].n;
    for (int b = 0; b < 2; b++) if (e->low[b].n > st->refills_max) st->refills_max = e->low[b].n;
    st->released += released;
    /* Every filling of each upper window. */
    sbh_reset(&e->memo);
    e->pool = pool_up;
    uint64_t pool_right[4];
    for (int b = 0; b < 2; b++) {
        e->band = b;
        e->deep = stop;
        sb_budget(e, 2 - b);
        if (b == 1 && e->nsol[0]) {
            /* A right filling holding a piece every left solution holds could
               never pair: leave those pieces out. Nothing is lost, but when the
               searches are cut short, where the left solutions mostly share
               their first rows, the right band's budget goes to fillings that
               can pair. (Every solution to row 15 holds one to row T.) */
            uint64_t all[4] = { ~0ULL, ~0ULL, ~0ULL, ~0ULL };
            for (uint32_t i = 0; i < e->nsol[0]; i++)
                for (int k = 0; k < 4; k++) all[k] &= e->sol[0][i].used[k];
            for (int k = 0; k < 4; k++) pool_right[k] = pool_up[k] & ~all[k];
            e->pool = pool_right;
        }
        if (sb_live(e, stop)) sb_window(e, b, true);
        else e->up[b].n = 0;
        if (g_incomplete_top) sb_extend(e, b);
        st->reach[b][e->deep]++;
        sb_pair_band(e, b, false);
        if (g_incomplete_top) sb_pair_band(e, b, true);
    }
    if (e->nsol[0]) st->left++;
    if (e->nsol[1]) st->right++;
    if (!e->nsol[0] || !e->nsol[1]) goto done;
    st->both++;
    if (!g_incomplete_top) { st->tickets += sb_tickets(o, x, e, false, false, st); goto done; }
    const uint32_t full = (e->nsol15[0] && e->nsol15[1]) ? sb_tickets(o, x, e, true, false, st) : 0;
    st->tickets += full;
    if (!full) {
        const uint32_t part = sb_tickets(o, x, e, false, true, st);
        st->part += part;
        if (part) st->pboards++;
    }
done:
    st->nodes += e->nodes;
    if (e->cut || e->cut_any) st->cut++;
    st->t += omp_get_wtime() - t0;
}

/* -- Matching count (--keep_fillable [B[,T]]) --------------------------------- *

   How many ways can the open cells still be matched? Deal the faces of the
   pieces left out at random onto the open cells' faces. With R[c] faces of
   inner colour c on the inner pieces left, W[c] of them claimed by the placed
   faces around the hole and by the inner faces of the edges left, colour c is
   dealt right in R! / ((R-W)/2)! ways, times a factor that depends on the
   hole's shape alone. The sum over c of ln R! - ln((R-W)/2)! therefore ranks
   the boards of one stop row. The faces are not free (four to a piece), so it
   ranks but does not estimate.

   A ticket adds two terms, each weighted by its fit to which tickets reach 246
   pieces: MT_CORNER ln(n + 0.3) per open inner cell with two or more known
   sides, n the pieces left that fit it, and MT_FRAME ln n! per frame colour, n
   the joints of that colour the open run of row 15 can hold. The column-major
   extension leaves holes of different sizes, and a bigger hole counts more ways
   whatever its colours: each open cell then costs MT_CELL (fitted; 6 to 12 do
   about as well), or T would keep the boards that got the least far. */
#define MT_CORNER 1.25
#define MT_FRAME  1.4
#define MT_CELL   8.0
#define MT_BIN    64                      /* histogram bins per unit of the count */
#define MT_BINS   (1024 * MT_BIN)
#define MT_STRIDE 4                       /* the probe searches every MT_STRIDE-th root */

static double   g_mt_lf[4 * NUM_PIECES + 1];             /* ln n! */
static uint8_t  g_mt_kind[NUM_PIECES];                   /* sides on the frame: 0 inner, 1 edge, 2 corner */
static uint8_t  g_mt_edge[NUM_PIECES][4];                /* an edge's sides, its frame side on top */
static uint64_t g_mt_boards = 0, g_mt_dropped = 0;       /* stop-row boards counted, dropped */
static uint64_t g_mt_tickets = 0, g_mt_searched = 0;     /* tickets queued, solid-searched */
static double   g_mt_probe_t = 0.0;

static void mt_init(void) {
    for (int n = 2; n <= 4 * NUM_PIECES; n++) g_mt_lf[n] = g_mt_lf[n - 1] + log(n);
    for (int p = 0; p < NUM_PIECES; p++) {
        g_mt_kind[p] = (uint8_t)wh_zeros(p);
        if (g_mt_kind[p] != 1) continue;
        int s = 0;
        while (seed_side((uint32_t)p, (uint32_t)s, 0) != 0) s++;
        for (int d = 0; d < 4; d++) g_mt_edge[p][d] = (uint8_t)seed_side((uint32_t)p, (uint32_t)s, d);
    }
}

/* The count of a board given cell by cell (DV_EMPTY: open), above a full stop row. */
static double mt_score(const uint16_t pid[NUM_PIECES], const uint8_t rot[NUM_PIECES], bool ticket) {
    int R[NUM_COLORS_TOTAL] = { 0 }, W[NUM_COLORS_TOTAL] = { 0 };
    int cw[NUM_COLORS_TOTAL] = { 0 }, ccw[NUM_COLORS_TOTAL] = { 0 };
    bool used[NUM_PIECES] = { false };
    for (int x = 0; x < NUM_PIECES; x++) if (pid[x] != DV_EMPTY) used[pid[x]] = true;
    uint16_t left[NUM_PIECES];
    int nl = 0;
    for (int p = 0; p < NUM_PIECES; p++) {
        if (used[p]) continue;
        if (g_mt_kind[p] == 0) {
            left[nl++] = (uint16_t)p;
            R[g_seed_top[p]]++; R[g_seed_right[p]]++; R[g_seed_bottom[p]]++; R[g_seed_left[p]]++;
        } else if (g_mt_kind[p] == 1) {
            W[g_mt_edge[p][2]]++;
            cw[g_mt_edge[p][1]]++; ccw[g_mt_edge[p][3]]++;
        }
    }
    double corners = 0.0;
    int open = 0;
    static const int step[4] = { PUZZLE_SIDE, 1, -PUZZLE_SIDE, -1 };
    for (int x = ((int)g_stop_row + 1) * PUZZLE_SIDE; x < NUM_PIECES; x++) {
        if (pid[x] != DV_EMPTY) continue;
        open++;
        const int r = x / PUZZLE_SIDE, c = x % PUZZLE_SIDE;
        const bool on[4] = { r < PUZZLE_SIDE - 1, c < PUZZLE_SIDE - 1, true, c > 0 };
        const bool inner = on[0] && on[1] && on[3];
        uint8_t need[4] = { LX_EMPTY, LX_EMPTY, LX_EMPTY, LX_EMPTY };
        int known = 0;
        for (int d = 0; d < 4; d++) {
            const int y = x + step[d];
            if (!on[d] || pid[y] == DV_EMPTY) continue;
            const int col = seed_side(pid[y], rot[y], (d + 2) & 3);
            need[d] = (uint8_t)col; known++;
            if (color_is_inner(col)) W[col] += inner ? 1 : -1;     /* an edge takes it, not an inner piece */
            else if (d == 3) cw[col]++;
            else if (d == 1) ccw[col]++;
        }
        if (!ticket || !inner || known < 2) continue;
        int n = 0;
        for (int i = 0; i < nl; i++) n += wh_rot(left[i], need) >= 0;
        corners += log(n + 0.3);
    }
    double s = 0.0;
    for (int c = 0; c < NUM_COLORS_TOTAL; c++) {
        if (color_is_inner(c)) s += g_mt_lf[R[c]] - g_mt_lf[R[c] > W[c] ? (R[c] - (W[c] > 0 ? W[c] : 0)) / 2 : 0];
        else if (ticket)       s += MT_FRAME * g_mt_lf[cw[c] < ccw[c] ? cw[c] : ccw[c]];
    }
    if (ticket && !alt_ext()) s -= MT_CELL * open;
    return s + MT_CORNER * corners;
}

/* The histogram bin of the stop-row board in x->rows. */
static int mt_board_bin(const BtCtx *x, int stop) {
    uint16_t pid[NUM_PIECES];
    uint8_t  rot[NUM_PIECES] = { 0 };
    for (int c = 0; c < NUM_PIECES; c++) pid[c] = DV_EMPTY;
    for (int r = 0; r <= stop; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            board_cell(x->rows, r, c, &pid[r * PUZZLE_SIDE + c], &rot[r * PUZZLE_SIDE + c]);
    const int b = (int)(mt_score(pid, rot, false) * MT_BIN);
    return b < 0 ? 0 : b >= MT_BINS ? MT_BINS - 1 : b;
}

/* The cut-off that keeps the best --keep_fillable B% of the probe's boards. */
static int mt_cutoff(int nt) {
    uint64_t n = 0, up = 0;
    for (int t = 0; t < nt; t++)
        if (g_bt_ctx[t]->mt_hist)
            for (int b = 0; b < MT_BINS; b++) n += g_bt_ctx[t]->mt_hist[b];
    for (int b = MT_BINS - 1; b > 0; b--) {
        for (int t = 0; t < nt; t++) if (g_bt_ctx[t]->mt_hist) up += g_bt_ctx[t]->mt_hist[b];
        if (up * 100 >= n * (uint64_t)g_mt_B) return b;
    }
    return 0;
}

/* --keep_fillable T: the configuration's tickets (or extended boards, or
   centre blocks), as dive slots, until solid_config ranks them and queues the
   best T% in their own order. */
static char  *g_mt_q = NULL;
static size_t g_mt_qn = 0, g_mt_qcap = 0;

static void mt_push(const char *slot) {
    if (g_mt_qn == g_mt_qcap) {
        g_mt_qcap = g_mt_qcap ? g_mt_qcap * 2 : 4096;
        g_mt_q = xrealloc(g_mt_q, g_mt_qcap * DIVE_SLOT_BYTES);
    }
    memcpy(g_mt_q + g_mt_qn++ * DIVE_SLOT_BYTES, slot, DIVE_SLOT_BYTES);
}

typedef struct { double s; uint32_t i; } MtRank;
static int mt_rank_cmp(const void *a, const void *b) {     /* best first, then queue order */
    const MtRank *p = a, *q = b;
    return p->s != q->s ? (p->s < q->s ? 1 : -1) : (p->i > q->i) - (p->i < q->i);
}

static void mt_select(void) {
    const size_t n = g_mt_qn, k = (n * (size_t)g_mt_T + 99) / 100;
    MtRank *v = xmalloc((n ? n : 1) * sizeof *v);
    bool *keep = calloc(n ? n : 1, sizeof *keep);
    if (!keep) fatal("out of memory");
    #pragma omp parallel for schedule(static) num_threads(g_nthreads > 0 ? g_nthreads : omp_get_max_threads())
    for (size_t i = 0; i < n; i++) {
        uint16_t pid[NUM_PIECES];
        const char *slot = g_mt_q + i * DIVE_SLOT_BYTES;
        memcpy(pid, slot, sizeof pid);
        v[i] = (MtRank){ mt_score(pid, (const uint8_t *)slot + sizeof pid, true), (uint32_t)i };
    }
    qsort(v, n, sizeof *v, mt_rank_cmp);
    for (size_t j = 0; j < k; j++) keep[v[j].i] = true;
    for (size_t i = 0; i < n; i++) {
        if (!keep[i]) continue;
        uint16_t pid[NUM_PIECES];
        const char *slot = g_mt_q + i * DIVE_SLOT_BYTES;
        memcpy(pid, slot, sizeof pid);
        dv_add(pid, (const uint8_t *)slot + sizeof pid);
    }
    g_mt_tickets += n; g_mt_searched += k;
    g_mt_qn = 0;
    free(v); free(keep);
}

/* -- Centre block (--center_block C[,R]) ------------------------------------- *

   Another alternative to the extension for the stop-row boards of the
   backtracker: the block of the C centre columns c0..c1 (c0 = 8 - ceil(C/2),
   c1 = 7 + floor(C/2)) above the stop row is filled up to row 15, row by row
   from the stop row up, each row left to right, row 15 with top edges. The two
   squares beside it, the top corners among them, are left open for the dives
   or the tail.

   The search is exact: every filling of the block with the pieces off the
   board, every joint matched (an inner piece inside; on row 15 an edge frame
   up, in rotations mode only an edge the configuration dealt to the top, in
   its spin). A clue cell in the block keeps its clue. Each complete filling
   leaves an open problem (the pieces left, the colours around the open cells),
   and each distinct one is written once. Under --incomplete_top a board with no
   complete filling is written to the partials at its longest run (the first
   found at the deepest cell) when that run completes the rows up to R.
   --extend_nodes bounds one board's search; order is fixed, so any thread
   count writes the same file. */

/* The problem left open: the pieces on the board and the colours each open
   cell above the stop row sees around it. */
static uint64_t cb_key(const SbCtx *e) {
    uint64_t h = splitmix64(0xCB10C4B10CULL ^ (uint64_t)g_cb_C << 8 ^ (uint64_t)e->S << 16);
    for (int k = 0; k < 4; k++) h = splitmix64(h ^ (e->kept[k] | e->used[k]));
    for (int y = (e->S + 1) * PUZZLE_SIDE; y < NUM_PIECES; y++) {
        if (e->face[y][0] != LX_EMPTY) continue;
        uint8_t need[4];
        sb_need(e, y, need);
        h = splitmix64(h ^ ((uint64_t)y << 32 | (uint64_t)need[0] << 24 | (uint64_t)need[1] << 16
                            | (uint64_t)need[2] << 8 | need[3]));
    }
    return h ? h : 1;
}

/* Lay the stop-row board out: what each cell holds, the block's open cells in
   search order, the pool. */
static void cb_setup(SbCtx *e, const RowChoice rows[EDGE_LEN], int stop, int orient) {
    board_arrays(rows, stop, ROWMASK_FULL, orient, NULL, e->pos, e->rot);
    e->S = stop;
    /* Only rows S..15 are ever read: the cells above the stop row and the
       stop row under them. */
    const int x0 = stop * PUZZLE_SIDE;
    for (int x = x0; x < NUM_PIECES; x++) { e->at[x] = SB_NONE; e->at_rot[x] = 0; e->only[x] = -1; }
    memset(e->kept, 0, sizeof e->kept);
    for (int p = 0; p < NUM_PIECES; p++) {
        if (e->pos[p] >= NUM_PIECES) continue;
        used_set(e->kept, (uint16_t)p);
        if ((int)e->pos[p] >= x0) { e->at[e->pos[p]] = (uint16_t)p; e->at_rot[e->pos[p]] = (uint8_t)e->rot[p]; }
    }
    if (orient >= 0)                      /* a clue cell in the block keeps its clue */
        for (int k = 0; k < CLUE_N; k++) {
            if (!clue_on(k)) continue;
            const ClueCell *cc = &g_clue[orient][k];
            if (cc->row <= stop || cc->col < g_cb_c0 || cc->col > g_cb_c1) continue;
            const int x = cc->row * PUZZLE_SIDE + cc->col;
            if (e->at[x] == SB_NONE && e->pos[cc->piece] >= NUM_PIECES) {
                e->at[x] = cc->piece; e->at_rot[x] = cc->spin;
                e->pos[cc->piece] = (uint32_t)x; e->rot[cc->piece] = cc->spin;
                used_set(e->kept, cc->piece);
            }
        }
    for (int x = x0; x < NUM_PIECES; x++) {
        const bool fixed = e->at[x] != SB_NONE;
        for (int d = 0; d < 4; d++)
            e->face[x][d] = fixed ? (uint8_t)seed_side(e->at[x], e->at_rot[x], d) : LX_EMPTY;
    }
    for (int k = 0; k < 4; k++) e->pool_all[k] = ~e->kept[k];
    for (int k = 0; k < CLUE_N; k++)
        if (clue_on(k))
            for (int o = 0; o < 4; o++) used_clear(e->pool_all, g_clue[o][k].piece);
    e->ncell = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        if (r > stop)
            for (int c = g_cb_c0; c <= g_cb_c1; c++)
                if (e->at[r * PUZZLE_SIDE + c] == SB_NONE) e->cell[e->ncell++] = (uint8_t)(r * PUZZLE_SIDE + c);
        e->rowend[r] = e->ncell;
    }
    e->needR = g_cb_R > stop ? e->rowend[g_cb_R] : 0;
}

/* Write one block: the stop-row board with the first n search cells filled. */
static void cb_emit(SbCtx *e, int n, const uint16_t *pid, const uint8_t *rot, uint64_t key, bool partial) {
    uint32_t pos[NUM_PIECES], rr[NUM_PIECES];
    memcpy(pos, e->pos, sizeof pos);
    memcpy(rr, e->rot, sizeof rr);
    for (int k = 0; k < n; k++) { pos[pid[k]] = e->cell[k]; rr[pid[k]] = rot[k]; }
    const BeamEntry *t = &e->bx->lvl[e->S];
    const int orient = ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) : -1;
    const uint8_t cc = g_corners_on ? tc_board_code(orient, t->used, t->rtop, e->S == PUZZLE_SIDE - 4) : 0;
    alt_push(e->o, e->bx, pos, rr, key, partial, cc);
}

/* Fill the block's cells d.., keeping the longest run and writing every
   distinct complete block. */
static void cb_dfs(SbCtx *e, int d) {
    if (d > e->best) {
        e->best = d;
        memcpy(e->bpid, e->ppid, (size_t)d * sizeof e->ppid[0]);
        memcpy(e->brot, e->prot, (size_t)d);
    }
    if (d == e->ncell) {
        if (e->nfull >= SB_TICKETS_MAX) return;
        const uint64_t key = cb_key(e);
        if (!sbh_put(&e->set, key, 1)) return;
        cb_emit(e, d, e->ppid, e->prot, key, false);
        e->nfull++;
        return;
    }
    const int x = e->cell[d];
    uint8_t need[4];
    sb_need(e, x, need);
    const int base = e->top;
    e->top += SB_MAXC;
    const int n = sb_cands(e, x, need, e->arena + base, true);
    const bool dealt = !g_free_edges && x / PUZZLE_SIDE == PUZZLE_SIDE - 1;   /* rotations mode, row 15 */
    for (int i = 0; i < n; i++) {
        const SbCand *c = &e->arena[base + i];
        if (dealt && g_spin[c->pid] != c->rot) continue;
        if (++e->nodes > e->cap) { e->cut = true; break; }
        used_set(e->used, c->pid);
        memcpy(e->face[x], c->f, 4);
        e->ppid[d] = c->pid; e->prot[d] = c->rot;
        cb_dfs(e, d + 1);
        memset(e->face[x], LX_EMPTY, 4);
        used_clear(e->used, c->pid);
        if (e->cut) break;
    }
    e->top = base;
}

/* --center_block for one stop-row board. */
static void cb_board(BtNode *o, BtCtx *x, int stop) {
    const double t0 = omp_get_wtime();
    if (!x->sb) x->sb = sb_new();
    SbCtx *e = x->sb;
    SbStats *st = &x->sbs;
    const BeamEntry *t = &x->lvl[stop];
    cb_setup(e, x->rows, stop, ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) : -1);
    e->nodes = 0; e->cap = ext_cap(); e->cut = false; e->top = 0; e->best = -1;
    e->pool = e->pool_all;
    memset(e->used, 0, sizeof e->used);
    sbh_reset(&e->set);
    e->o = o; e->bx = x; e->nfull = 0;
    st->boards++;
    cb_dfs(e, 0);
    int row = stop;                       /* the last row the longest run completes */
    while (row < PUZZLE_SIDE - 1 && e->rowend[row + 1] <= e->best) row++;
    st->reach[0][row]++;
    st->cells += (uint64_t)e->best;
    if (e->nfull) {
        st->both++; st->tickets += e->nfull;
        if (e->nfull >= SB_TICKETS_MAX) st->ceiling++;
    } else if (g_incomplete_top && e->best >= e->needR) {
        for (int d = 0; d < e->best; d++) {
            used_set(e->used, e->bpid[d]);
            for (int s = 0; s < 4; s++) e->face[e->cell[d]][s] = (uint8_t)seed_side(e->bpid[d], e->brot[d], s);
        }
        cb_emit(e, e->best, e->bpid, e->brot, cb_key(e), true);
        for (int d = 0; d < e->best; d++) memset(e->face[e->cell[d]], LX_EMPTY, 4);
        memset(e->used, 0, sizeof e->used);
        st->part++;
    }
    st->nodes += e->nodes;
    if (e->cut) st->cut++;
    st->t += omp_get_wtime() - t0;
}

static void bt_out_push(BtNode *o, BtCtx *x, int stop, bool brk) {
    if (alt_ext()) {
        if (g_sb_K) sb_board(o, x, stop); else cb_board(o, x, stop);
        /* A board's bands may take up to --extend_nodes nodes, many backtracker
           node checks' worth: look at the clock after each board. */
        if (g_stop || omp_get_wtime() >= x->deadline) {
            x->abort = true;
            #pragma omp atomic write
            g_bt.abort = true;
        }
        return;
    }
    bt_out_grow(o);
    const BeamEntry *t = &x->lvl[stop];
    const int orient = ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) : -1;
    Ext ext;
    int layers = 0;
    /* --incomplete_top: the extension's second pass, with one break, for
       one-break stop rows and, when the dives add breaks anyway, every board. */
    const bool ext_brk = bt_breaks() && (brk || dive_form());
    if (g_unlock_right) {
        /* K = --backtrack_min_col band columns may stay open: layers 1..H-K must be whole. */
        const int need = (int)(g_unlock_right - g_bt_min_col);
        if (layer_extend(x->rows, stop, orient, &ext, &layers, ext_brk ? need : -1)) x->ext_nodes_cap++;
        if (layers < need) {
            if (brk) x->brk_mincol++; else x->cut_mincol++;
            return;
        }
    } else {
        const int brk_K = ext_brk ? (int)g_bt_min_col : -1;
        if (extend_board(t->used, t->rtop, stop, orient, &ext, brk_K)) x->ext_nodes_cap++;
        if (g_bt_min_col && ext_columns(&ext, stop) < (int)g_bt_min_col) {
            if (brk) x->brk_mincol++; else x->cut_mincol++;
            return;
        }
    }
    o->off[o->n] = o->len;
    o->fp[o->n]  = board_fingerprint(x->rows, stop);
    o->cc[o->n]  = g_corners_on
                 ? tc_board_code(orient, t->used, t->rtop, stop == PUZZLE_SIDE - 4) : 0;
    o->rs[o->n]  = (uint8_t)(g_top_n ? top_free(t->used) : 0);
    o->ex[o->n]  = (uint8_t)ext.n;
    o->cp[o->n]  = ext.cap.n;
    o->ly[o->n]  = (uint8_t)layers;
    o->pk[o->n]  = brk;
    o->eb[o->n]  = ext.brk >= 0;
    if (ext.brk >= 0) x->ext_brk++;
    if (brk) {
        /* A one-break board: dedup keys over its stop row against the pieces
           below it, and the text line -- or, under --end_dive, the slot its
           own dive batch takes. */
        uint16_t seq[EDGE_LEN + 1];
        for (int c = 1; c <= brk_keys_n(); c++) { uint8_t rt; board_cell(x->rows, stop, c, &seq[c - 1], &rt); }
        partial_keys(x->lvl[stop - 1].used, PART_BRK, orient, seq, brk_keys_n(),
                     &o->pkey[(size_t)o->n * (EDGE_LEN + 1)]);
        o->sc[o->n] = 0;
        const int len = dive_form()
            ? prepare_board(x->rows, stop, orient, &ext, o->buf + o->len, &o->sc[o->n])
            : format_board_tail(x->rows, stop, ROWMASK_FULL, orient, &ext, o->buf + o->len);
        o->len += (size_t)len;
        o->n++;
        return;
    }
    const int len = prepare_board(x->rows, stop, orient, &ext, o->buf + o->len, &o->sc[o->n]);
    /* --backtrack_unlock_right without dives: --emit_score, when given, is a
       floor on the extended board's matched edges. */
    if (score_cuts() && o->sc[o->n] < g_emit_score) {
        x->cut_score++;
        return;
    }
    o->len += (size_t)len;
    o->n++;
    x->kept++;
}

static void bt_row(BtCtx *x, int row);

/* The clue orientation row `row` is filled under (-1: none yet). */
static inline int bt_orient(const BtCtx *x, int row) {
    return (x->flags[row] & FLAG_ORIENT_SET) ? (int)(x->flags[row] & FLAG_ORIENT_MASK) : -1;
}

/* The corner cut. Filters the parent level's alive lists (every live block at
   the root) against board t, stores them at `row`, and returns whether some
   slot the board may still use keeps at least one corner (TL or TR) alive. A
   path ends only when both corners are dead; one dead corner is left to the
   dives. */
static bool bt_corners_ok(BtCtx *x, int row, const BeamEntry *t) {
    const bool at12 = (row == PUZZLE_SIDE - 4);
    const bool root = (row == x->root_row);
    const int orient = ENTRY_HAS_ORIENT(t) ? (int)ENTRY_ORIENT(t) : -1;
    bool any = false;
    for (int s = 0; s < 4; s++) {
        x->cn[row][s][TC_TL] = x->cn[row][s][TC_TR] = 0;
        if (!(g_tc_slots & (1u << s))) continue;
        if (g_tc_clued && orient >= 0 && s != orient) continue;
        for (int k = 0; k < 2; k++) {
            if (at12 && g_tc_clued && t->rtop[k ? PUZZLE_SIDE - 3 : 2] != g_tc_clue_bottom[s][k])
                continue;
            const int n_src = root ? g_tc_live_n[s][k] : x->cn[row - 1][s][k];
            const uint16_t *src = x->cl[row - 1][s][k];
            uint16_t *dst = x->cl[row][s][k];
            int n = 0;
            for (int q = 0; q < n_src; q++) {
                const int i = root ? q : src[q];
                if (tc_alive(s, k, i, t->used, t->rtop, at12)) dst[n++] = (uint16_t)i;
            }
            x->cn[row][s][k] = (uint16_t)n;
        }
        if (x->cn[row][s][TC_TL] || x->cn[row][s][TC_TR]) any = true;
    }
    return any;
}

/* The top-row near-duplicate test: does stop row b repeat a's columns 1..K
   exactly and differ from it in at most one other cell (columns K+1..15)? A
   board with a new piece in columns 1..K is never a near duplicate -- those
   columns are where the extension starts from. Under --backtrack_unlock_right
   the row ends at column W and K counts band columns instead: all of columns
   1..W are compared. (--sideburns uses the twin table instead: sb_twin_keys.) */
static bool top_near_dup(const RowChoice *a, const RowChoice *b) {
    const int K = g_unlock_right ? 0 : (int)g_bt_min_col;
    for (int c = 1; c <= K; c++) if (a->ci[c - 1] != b->ci[c - 1]) return false;
    int diff = g_unlock_right ? 0 : (a->rterm != b->rterm);
    for (int c = K + 1; c <= g_last_inner && diff <= 1; c++) diff += (a->ci[c - 1] != b->ci[c - 1]);
    return diff <= 1;
}

/* Row `row` is complete in x->rows[row]: commit, test, then go up or emit.

   At the stop row, the near-duplicate filter compares the row with the last
   stop row that was not itself rejected, emitted or not: if the previous board
   could not fill the columns, its near twin will not either, and if it could,
   the twin's extension and dives would only repeat its own. The reference is
   cleared wherever the search may hand a subtree to another thread (rows up to
   split_max, and at the start of every job), so each subtree is judged the
   same way whichever thread runs it, and the output does not depend on the
   thread count. Under --sideburns the twin table replaces the reference: a
   board is dropped when its stop row is within one centre cell of any board
   of the configuration in the table (sb_twin_keys). */
static void bt_close_row(BtCtx *x, int row) {
    BeamEntry *t = &x->lvl[row];
    *t = x->lvl[row - 1];
    bt_commit(t, row, &x->rows[row]);
    t->depth = (uint16_t)row;
    t->flags = x->flags[row];
    const bool brk = x->brk_col >= 0;     /* only ever set on the stop row */
    if (!(brk ? parity_ok_break(t, x->brk_a, x->brk_b) : parity_ok(t))) { x->cut_parity++; return; }
    if (g_corners_on && !bt_corners_ok(x, row, t)) { x->cut_corner++; return; }
    if (g_exhaust_inner) {
        x->exin_ck[row]++;
        const int why = exin_ok(t, last_inner(row), row, g_verbose ? x->exin_hl[row] : NULL,
                                g_verbose ? x->exin_hr[row] : NULL);
        if (why >= 0) { x->cut_exhaust++; x->exin_cut[why][row]++; return; }
        double mean;
        (void)exin_worst(t, last_inner(row), row, &mean);
        x->exin_res[row] += mean; x->exin_resn[row]++;
    }
    if (brk) {                            /* the partial dedup at commit replaces the near-dup filter */
        x->fill_brk++;
        bt_out_push(bt_out(x), x, row, true);
        return;
    }
    x->fill[row]++;
    if ((uint32_t)row == g_stop_row) {
        if (g_hinges) hg_stop_row(x, row);
        if (g_mt_B < 100) {               /* before the twin table: a dropped board shadows none */
            const int b = mt_board_bin(x, row);
            if (g_bt.mt_probe) { x->mt_hist[b]++; return; }
            if (b < g_bt.mt_cutoff) { x->mt_cut++; return; }
        }
        if (g_top_dedup && g_sb_K) {
            uint64_t key[PUZZLE_SIDE];
            const int n = sb_twin_keys(&x->rows[row], key);
            if (sb_twin_seen(key, n)) { x->near_dup++; return; }
            sb_twin_put(key, n);
            bt_out_push(bt_out(x), x, row, false);
            return;
        }
        if (g_top_dedup) {
            if (x->ref_ok && top_near_dup(&x->ref, &x->rows[row])) { x->near_dup++; return; }
            x->ref = x->rows[row]; x->ref_ok = true;
        }
        bt_out_push(bt_out(x), x, row, false);
        return;
    }
    if (row <= x->split_max) {
        x->ref_ok = false;
        if (x->col) col_forget(x->col);
        if (bt_hungry()) { bt_spawn(x, row); return; }
    }
    if (!g_hinges) { bt_row(x, row + 1); return; }
    hg_open(x, row);
    bt_row(x, row + 1);
    hg_close(x, row);
}

/* -- The min-col checks, as the row-major search meets them ------------------ */

/* Can column 1 still be stacked to row 14 above row `row`, whose column-1
   piece is placed? Cuts and unknowns are counted here. */
static bool bt_col_ok(BtCtx *x, int row) {
    const int orient = bt_orient(x, row);
    if (!x->col) x->col = col_new();
    ColCheck *s = x->col;
    uint64_t rel[4];
    ext_release_mask(orient, rel);
    for (int k = 0; k < 4; k++) s->used[k] = x->used[row][k] & ~rel[k];
    ext_avail(s->used, s->avail);
    s->fix = ext_fix_of(orient);
    s->kbits = (uint64_t)(orient + 1) << 12;
    s->stop = (int)g_stop_row;
    s->steps = 0; s->unknown = false;
    s->wit[0] = s->wit[1] = s->wit[2] = s->wit[3] = 0;
    const int c0 = (g_random_edges && (uint32_t)row == g_stop_row) ? g_cur_left->p[row]->top : 0;
    const bool ok = col_reach(s, row + 1, c0, g_cat[x->rows[row].ci[0]].top);
    if (s->unknown) { x->strip_unknown++; return true; }
    if (!ok) { x->cut_col++; return false; }
    return true;
}

/* Stop row S, column c (<= K) just placed with top colour B: the extension
   must put a piece on (S+1, c), so some piece it may use has to sit on B --
   with the left column's colour beside it in column 1 (rotations mode), the
   colour a clue cell next to it or above it wants, and a top the border pool
   still carries on row 14. A clue cell takes only its clue; a clue cell of
   unknown orientation ends the extension, so the board cannot fill column c. */
static bool bt_top_fits(BtCtx *x, int row, int c, int B) {
    const int orient = bt_orient(x, row);
    const int16_t *fix = ext_fix_of(orient);
    const int y = (row + 1) * PUZZLE_SIDE + c;
    const int f = fix[y];
    if (f == -2) return false;
    if (f >= 0) return g_cat[f].bottom == B;
    uint64_t u[4], rel[4];
    ext_release_mask(orient, rel);
    for (int k = 0; k < 4; k++) u[k] = x->used[row][k] & ~rel[k];
    const bool top = (row + 1 == EDGE_LEN);
    int avail[NUM_COLORS_TOTAL];
    if (top) ext_avail(u, avail);
    const int rf = c < EDGE_LEN ? fix[y + 1] : -1, uf = !top ? fix[y + PUZZLE_SIDE] : -1;
    const int need_r = rf >= 0 ? g_cat[rf].left : -1, need_t = uf >= 0 ? g_cat[uf].bottom : -1;
    const int Lfix = (c == 1 && !g_random_edges) ? g_cur_left->right[row + 1] : -1;
    const int L0 = Lfix >= 0 ? Lfix : COLOR_MIN, L1 = Lfix >= 0 ? Lfix : COLOR_MAX;
    for (int L = L0; L <= L1; L++)
        for (int k = 0; k < g_lb_count[L][B]; k++) {
            const Oriented *o = &g_cat[g_lb_bucket[L][B][k]];
            if (need_r >= 0 && o->right != need_r) continue;
            if (need_t >= 0 && o->top != need_t) continue;
            if (top && avail[o->top] <= 0) continue;
            if (used_test(u, o->piece_id)) continue;
            return true;
        }
    return false;
}

/* --incomplete_top: may stop-row column `col` take the row's one break? */
static inline bool bt_may_break(const BtCtx *x, int row, int col) {
    return bt_breaks() && x->brk_col < 0 && (uint32_t)row == g_stop_row
        && col > (g_unlock_right ? 0 : (int)g_bt_min_col)
        && !__atomic_load_n(&g_partials_full, __ATOMIC_RELAXED);
}

/* Fill column `col` of row `row`, whose left neighbour exposes colour L. */
static void bt_cell(BtCtx *x, int row, int col, int L) {
    if (x->abort) return;
    if ((++x->nodes & 0xFFFFu) == 0) {
        bool other;
        #pragma omp atomic read
        other = g_bt.abort;
        if (other || g_stop || omp_get_wtime() >= x->deadline) {
            x->abort = true;
            #pragma omp atomic write
            g_bt.abort = true;
            return;
        }
    }
    /* --backtrack_min_col: the column before this one was just placed. */
    if (g_col_check) {
        if (col == 2 && !bt_col_ok(x, row)) return;
        if ((uint32_t)row == g_stop_row && col >= 3 && col - 1 <= (int)g_bt_min_col
            && !bt_top_fits(x, row, col - 1, g_cat[x->rows[row].ci[col - 2]].top)) {
            x->cut_col++;
            return;
        }
    }
    const int B = x->lvl[row - 1].rtop[col];
    RowChoice *mv = &x->rows[row];
    uint64_t *used = x->used[row];
    if (col > last_inner(row)) {
        /* --backtrack_unlock_right: a narrow row ends at column W, before the band. */
        if (col != PUZZLE_SIDE - 1) { bt_close_row(x, row); return; }
        if (L < 0 || L >= NUM_COLORS_TOTAL) return;
        for (int kt = 0; kt < g_edge_term_by_left_n[L]; kt++) {
            int ti = g_edge_term_by_left[L][kt];
            const Oriented *term = &g_edge_term[ti];
            if (term->bottom != B || used_test(used, term->piece_id)) continue;
            mv->rterm = (uint8_t)ti;
            bt_close_row(x, row);
            if (x->abort) return;
        }
        /* The one break on the right edge: its left joint only (the bottom
           one is frame against frame). */
        if (!bt_may_break(x, row, col)) return;
        for (int c2 = COLOR_MIN; c2 <= COLOR_MAX; c2++) {
            if (c2 == L) continue;
            for (int kt = 0; kt < g_edge_term_by_left_n[c2]; kt++) {
                int ti = g_edge_term_by_left[c2][kt];
                const Oriented *term = &g_edge_term[ti];
                if (term->bottom != B || used_test(used, term->piece_id)) continue;
                mv->rterm = (uint8_t)ti;
                x->brk_col = col; x->brk_a = L; x->brk_b = c2;
                bt_close_row(x, row);
                x->brk_col = -1;
                if (x->abort) return;
            }
        }
        return;
    }
    if (!color_is_inner(L) || !color_is_inner(B)) return;
    const int kind = x->pin_kind[row][col];
    if (kind == PIN_PIECE) {
        /* The clue piece is reserved in the used mask from the start, so it is
           placed here without the used test -- it can sit nowhere else. */
        const uint16_t ci = x->pin_val[row][col];
        const Oriented *o = &g_cat[ci];
        if (o->left != L || o->bottom != B) return;
        mv->ci[col - 1] = ci;
        bt_cell(x, row, col + 1, o->right);
        return;
    }
    const bool top_pin = (kind == PIN_TOPCOLOR), right_pin = (kind == PIN_RIGHTCOLOR);
    const int nb = g_lb_count[L][B];
    for (int k = 0; k < nb; k++) {
        const int ci = g_lb_bucket[L][B][k];
        const Oriented *o = &g_cat[ci];
        if (top_pin && o->top != x->pin_val[row][col]) continue;
        if (right_pin && o->right != x->pin_val[row][col]) continue;
        const uint16_t pid = o->piece_id;
        if (used_test(used, pid)) continue;
        used_set(used, pid);
        mv->ci[col - 1] = (uint16_t)ci;
        bt_cell(x, row, col + 1, o->right);
        used_clear(used, pid);
        if (x->abort) return;
    }
    /* The stop row's one break, after every matched piece: a piece that
       matches the cell below but not the left neighbour (side 0), then one
       that matches the left neighbour but not the cell below (side 1). */
    if (!bt_may_break(x, row, col)) return;
    for (int side = 0; side < 2; side++)
        for (int c2 = COLOR_MIN; c2 <= COLOR_MAX; c2++) {
            if (c2 == (side ? B : L)) continue;
            const int Lk = side ? L : c2, Bk = side ? c2 : B;
            for (int k = 0; k < g_lb_count[Lk][Bk]; k++) {
                const int ci = g_lb_bucket[Lk][Bk][k];
                const Oriented *o = &g_cat[ci];
                if (top_pin && o->top != x->pin_val[row][col]) continue;
                if (right_pin && o->right != x->pin_val[row][col]) continue;
                const uint16_t pid = o->piece_id;
                if (used_test(used, pid)) continue;
                used_set(used, pid);
                mv->ci[col - 1] = (uint16_t)ci;
                x->brk_col = col; x->brk_a = side ? B : L; x->brk_b = c2;
                bt_cell(x, row, col + 1, o->right);
                x->brk_col = -1;
                used_clear(used, pid);
                if (x->abort) return;
            }
        }
}

static void bt_set_pins(BtCtx *x, int row, const int pin_idx[3], const int pin_kind[3],
                        const uint16_t pin_val[3]) {
    memset(x->pin_kind[row], -1, sizeof x->pin_kind[row]);
    if (!pin_idx) return;
    for (int s = 0; s < 3; s++) {
        if (pin_idx[s] < 0) continue;
        int c = 1 + s * CHAIN_LEN + pin_idx[s];
        if (c > last_inner(row)) continue;    /* a band column: never searched */
        x->pin_kind[row][c] = (int8_t)pin_kind[s];
        x->pin_val[row][c]  = pin_val[s];
    }
}

/* --backtrack_unlock_right with --clue_corners: the row-13 clues, which the
   beam's pin schedule leaves out. A clue whose cell is in the block (a stop row
   of 13) is placed there, as the row-2 ones are; a block cell right under a
   clue shows its bottom colour, and a block cell right left of one, the clue
   being in the band, shows its left colour. So a clue on the board never breaks
   against the block. The clue piece is reserved from the start, as every clue
   is, so a pinned cell is its only place. */
static void bt_band_pins(BtCtx *x, int row, int orient) {
    if (!g_band_pins || orient < 0) return;
    const int W = g_last_inner;
    for (int k = CLUE_TOP_LEFT; k <= CLUE_TOP_RIGHT; k++) {
        const ClueCell *cc = &g_clue[orient][k];
        const int r = cc->row, c = cc->col;
        const bool in_block = unlock_in_block(r, c);
        const Oriented *o = &g_cat[g_clue_ci[orient][k]];
        if (in_block && row == r) {
            x->pin_kind[row][c] = PIN_PIECE;
            x->pin_val[row][c]  = g_clue_ci[orient][k];
        } else if (row == r - 1 && unlock_in_block(row, c)) {
            x->pin_kind[row][c] = PIN_TOPCOLOR;
            x->pin_val[row][c]  = o->bottom;
        } else if (!in_block && row == r && unlock_narrow(r) && c == W + 1) {
            x->pin_kind[row][c - 1] = PIN_RIGHTCOLOR;
            x->pin_val[row][c - 1]  = o->left;
        }
    }
}

/* Start row `row` on top of x->lvl[row - 1], once per clue branch it owes. */
static void bt_row(BtCtx *x, int row) {
    const BeamEntry *p = &x->lvl[row - 1];
    const int L = g_cur_left->right[row];
    if (!color_is_inner(L)) return;
    if (g_clue_mask) {
        int pi[3], pk[3]; uint16_t pv[3];
        if (ENTRY_HAS_ORIENT(p)) {
            if (clue_pins_for(row, (int)ENTRY_ORIENT(p), pi, pk, pv)) {
                bt_set_pins(x, row, pi, pk, pv);
                bt_band_pins(x, row, (int)ENTRY_ORIENT(p));
                memcpy(x->used[row], p->used, sizeof x->used[row]);
                x->flags[row] = p->flags;
                bt_cell(x, row, 1, L);
                return;
            }
        } else {
            /* A branch that pins only the colour a clue will sit on is a subset
               of the deferred branch whenever deferring is allowed: the same
               filling stays unassigned and commits one row up, where the same
               orientation pins the clue piece itself. The beam needs that early
               commit to rank and prune; an exhaustive search would only find
               every such board twice. */
            const bool may_defer = row < g_clue_last_assign;
            bool any = false;
            for (int o = 0; o < 4 && !x->abort; o++) {
                if (!(g_clue_orients & (1u << o))) continue;
                if (!clue_pins_for(row, o, pi, pk, pv)) continue;
                any = true;
                bool places_piece = false;
                for (int sg = 0; sg < 3; sg++)
                    if (pi[sg] >= 0 && pk[sg] == PIN_PIECE) places_piece = true;
                if (may_defer && !places_piece) continue;
                bt_set_pins(x, row, pi, pk, pv);
                bt_band_pins(x, row, o);
                memcpy(x->used[row], p->used, sizeof x->used[row]);
                x->flags[row] = (uint8_t)(o | FLAG_ORIENT_SET);
                bt_cell(x, row, 1, L);
            }
            if (any && !may_defer) return;
        }
    }
    bt_set_pins(x, row, NULL, NULL, NULL);
    bt_band_pins(x, row, ENTRY_HAS_ORIENT(p) ? (int)ENTRY_ORIENT(p) : -1);
    memcpy(x->used[row], p->used, sizeof x->used[row]);
    x->flags[row] = p->flags;
    bt_cell(x, row, 1, L);
}

/* --end_dive: the one-break boards of the configuration in flight, as dive
   slots, for their own batch (dive_config). */
static char  *g_brk_q = NULL;
static size_t g_brk_qn = 0, g_brk_qcap = 0;
/* ... and what their batches wrote: by score, in all, this configuration's
   count and best; the perfect batch's best (dv_last_best is the last batch's). */
static uint64_t g_brk_hist[DV_EDGES + 1], g_brk_written = 0, g_brk_cfg_written = 0;
static int      g_brk_cfg_best = -1, g_dive_cfg_best = -1;
static void brk_row_written(int score) {
    g_brk_hist[score]++; g_brk_written++; g_brk_cfg_written++;
    if (score > g_brk_cfg_best) g_brk_cfg_best = score;
}

/* One one-break board, in commit order: the partial dedup (the same pieces
   below the stop row, at most one stop-row cell different), then the file or
   the dive queue. */
static void bt_partial_out(const BtNode *o, uint32_t i, size_t end, uint64_t sol_idx);
static void bt_emit_break(const BtNode *o, uint32_t i, size_t end) {
    if (!partial_dedup_accept(&o->pkey[(size_t)i * (EDGE_LEN + 1)], brk_keys_n())) return;
    if (partial_cap_drop()) return;       /* under --end_dive: the first N are dived */
    g_part_total[PART_BRK]++; g_part_count[PART_BRK]++; g_partial_count++;
    if (o->eb[i]) g_bt_run.ext_brk_part++;
    bt_partial_out(o, i, end, g_partial_total++);
}

/* One --sideburns or --center_block partial (PART_TOP), in commit order: each
   open problem once, then the file or the dive queue. */
static void bt_emit_top(const BtNode *o, uint32_t i, size_t end) {
    if (!htable_insert(o->fp[i])) return;
    if (partial_cap_drop()) return;
    g_part_total[PART_TOP]++; g_part_count[PART_TOP]++; g_partial_count++;
    bt_partial_out(o, i, end, g_partial_total++);
}

/* A partial's line in _partial.csv, or under --end_dive its slot in the dive
   batch of the partials. */
static void bt_partial_out(const BtNode *o, uint32_t i, size_t end, uint64_t sol_idx) {
    if (g_solid) {                  /* the same solid batch as the perfect boards */
        if (!solid_room()) return;
        uint16_t pid[NUM_PIECES];
        memcpy(pid, o->buf + o->off[i], sizeof pid);
        dv_add(pid, (const uint8_t *)o->buf + o->off[i] + sizeof pid);
        g_solid_queued++;
        return;
    }
    if (g_end_dive) {
        if (g_brk_qn == g_brk_qcap) {
            g_brk_qcap = g_brk_qcap ? g_brk_qcap * 2 : 256;
            g_brk_q = xrealloc(g_brk_q, g_brk_qcap * DIVE_SLOT_BYTES);
        }
        memcpy(g_brk_q + g_brk_qn++ * DIVE_SLOT_BYTES, o->buf + o->off[i], DIVE_SLOT_BYTES);
        return;
    }
    FILE *fp = g_partial_fp[PFILE_TWO];
    if (!fp) return;
    fprintf(fp, "%s, %" PRIu64, g_board_id_str, sol_idx);
    fwrite(o->buf + o->off[i], 1, end - o->off[i], fp);
}

/* Write one finished root: its boards and its hand-offs' boards, in DFS order.
   Called under g_bt.commit, so dedup, the file and the dive queue see the roots
   one at a time and in rank order. */
static void bt_emit_node(const BtNode *o, uint64_t *boards) {
    if (!o) return;
    uint32_t k = 0;
    for (uint32_t i = 0; i <= o->n; i++) {
        while (k < o->nkid && o->kid_at[k] == i) bt_emit_node(o->kid[k++], boards);
        if (i == o->n) break;
        const size_t end = (i + 1 < o->n) ? o->off[i + 1] : o->len;
        if (o->pk[i] == 2) { bt_emit_top(o, i, end); continue; }
        if (o->pk[i]) { bt_emit_break(o, i, end); continue; }
        (*boards)++;
        if (!htable_insert(o->fp[i])) { g_bt.dup++; continue; }
        const uint64_t at = emit_board_line(o->buf + o->off[i], end - o->off[i]);
        g_stats.emitted_total++; g_bt.emitted++;
        if (o->eb[i]) g_bt_run.ext_brk_full++;
        if (!dive_form()) { g_score_hist[o->sc[i]]++; top_add(&g_top_score, o->sc[i], at); }
        if (alt_ext()) g_sb_written++;
        else if (g_extend_nodes) {
            /* --backtrack_unlock_right: whole layers rather than whole columns */
            const int n = o->ex[i], cols = g_unlock_right ? o->ly[i]
                                         : g_cap_top ? cap_cols(o->cp[i]) : ext_cols_n(n, (int)g_stop_row);
            g_ext_hist[n]++;
            if (!dive_form()) top_add(&g_top_ext, n, at);
            g_bt_run.ext_cells += (uint64_t)n; g_bt_run.ext_cols += (uint64_t)cols;
            if (n > g_bt_run.ext_max) g_bt_run.ext_max = n;
            if (cols > g_bt_run.ext_cols_max) g_bt_run.ext_cols_max = cols;
            if (n > g_bt_run.cfg_ext_max) g_bt_run.cfg_ext_max = n;
            if (g_cap_top) { g_bt_run.cap_cells += o->cp[i]; g_bt_run.cap_boards++; }
        }
        if (g_corners_on) tc_tally(o->cc[i]);
        rsv_tally(o->rs[i]);
    }
}

/* --max_emitted counts written boards; under --end_dive it caps the dived
   output instead and never stops the search. */
static inline bool bt_budget_spent(void) {
    return g_max_partials && !dive_form()
        && g_stats.emitted_total + partials_in_budget() >= g_max_partials;
}

/* Write root r -- or, once the budget is spent, drop it: the written count then
   overshoots --max_emitted by at most one root's boards. */
static void bt_commit_root(uint32_t r) {
    BtRoot *br = &g_bt.slot[r % g_bt.win];
    if (!bt_budget_spent()) {
        uint64_t boards = 0;
        bt_emit_node(br->node, &boards);
        if (boards) g_bt.roots_emitting++;
    }
    bt_node_free(br->node);
    br->node = NULL;
}

/* Write every root that is done and has no unwritten root before it. Whoever
   holds the lock does the writing; the others go back to searching. */
static void bt_try_commit(void) {
    if (!omp_test_lock(&g_bt.commit)) return;
    for (;;) {
        uint32_t c, next;
        #pragma omp atomic read
        c = g_bt.cursor;
        #pragma omp atomic read
        next = g_bt.next;
        if (c >= next) break;
        int pending;
        #pragma omp atomic read
        pending = g_bt.slot[c % g_bt.win].pending;
        if (pending) break;
        #pragma omp flush
        bt_commit_root(c);
        #pragma omp atomic write
        g_bt.cursor = c + 1;
        if (bt_budget_spent()) {             /* stop claiming and searching */
            #pragma omp atomic write
            g_bt.abort = true;
        }
    }
    omp_unset_lock(&g_bt.commit);
}

/* One job of the search: rebuild the board it starts from and search above. */
static void bt_run_job(BtCtx *x, const BtJob *j) {
    const int N = g_bt.N;
    BtNode *handoff = j->out;             /* lives through this call; never NULL for a hand-off */
    const PoolEntry *pe = &g_bt.ctx->pool[g_bt.ctx->keep[j->root]];
    collect_rows(g_bt.ctx, &g_bt.beam[pe->parent], x->rows);
    x->rows[N] = pe->mv;
    BeamEntry *r = &x->lvl[N];
    if (g_unlock_right && g_unlock_row <= (uint32_t)N) {   /* rows U..N give back columns W+1..15 */
        *r = g_bt.border;
        for (int row = 1; row <= N; row++) bt_commit(r, row, &x->rows[row]);
    } else {
        *r = g_bt.beam[pe->parent];
        commit_row(r, N, &pe->mv);
    }
    r->depth = (uint16_t)N; r->flags = pe->flags;
    if (g_bt.mt_probe && j->k == N && j->root % MT_STRIDE) return;
    x->out = j->out_slot ? j->out_slot : &handoff;
    x->deadline = g_bt.deadline; x->root = j->root;
    x->ref_ok = false;
    x->brk_col = -1;
    if (x->col) col_forget(x->col);
    #pragma omp atomic read
    x->abort = g_bt.abort;
    if (x->abort) return;
    if (j->k == N) {
        x->root_row = N;
        if (g_corners_on && !bt_corners_ok(x, N, r)) { x->cut_corner++; return; }
        if (g_hinges) { hg_open(x, N); x->hg_job_open = true; }
        bt_row(x, N + 1);
        return;
    }
    /* A hand-off: its rows were complete and legal when they were handed off.
       Its corner lists are rebuilt from the catalog rather than from the levels
       below -- the same lists, since a block dead at one row stays dead above
       it (used pieces never come back). */
    for (int row = N + 1; row <= j->k; row++) {
        x->rows[row] = j->rows[row - N - 1];
        BeamEntry *t = &x->lvl[row];
        *t = x->lvl[row - 1];
        bt_commit(t, row, &x->rows[row]);
        t->depth = (uint16_t)row;
        t->flags = j->flags[row - N - 1];
    }
    x->root_row = j->k;
    if (g_corners_on) (void)bt_corners_ok(x, j->k, &x->lvl[j->k]);
    if (g_hinges) { hg_open(x, j->k); x->hg_job_open = true; }
    bt_row(x, j->k + 1);
}

/* A job, with --emit_hinges' bookkeeping around it. */
static void bt_run_job_hg(BtCtx *x, const BtJob *j) {
    if (!g_hinges) { bt_run_job(x, j); return; }
    hg_job_begin(x, j);
    bt_run_job(x, j);
    hg_job_end(x, j);
}

static void bt_job_done(uint32_t root) {
    BtRoot *br = &g_bt.slot[root % g_bt.win];
    int left;
    #pragma omp flush
    #pragma omp atomic capture seq_cst
    left = --br->pending;
    if (left == 0) bt_try_commit();
}

/* One pass over the roots, from clean counters: every thread takes hand-offs and
   roots until none are left. */
static void bt_search(int nt, int N) {
    g_bt.qhead = g_bt.qn = 0;
    g_bt.next = g_bt.cursor = 0;
    g_bt.abort = false;
    g_bt.emitted = g_bt.roots_emitting = g_bt.dup = 0;
    const int split_max = N + BT_SPLIT_ROWS < (int)g_stop_row - 1
                        ? N + BT_SPLIT_ROWS : (int)g_stop_row - 1;
    for (int t = 0; t < nt; t++) {
        BtCtx *x = g_bt_ctx[t];
        x->nodes = x->cut_parity = x->cut_corner = 0;
        x->cut_exhaust = 0;
        memset(x->exin_ck, 0, sizeof x->exin_ck); memset(x->exin_cut, 0, sizeof x->exin_cut);
        memset(x->exin_res, 0, sizeof x->exin_res); memset(x->exin_resn, 0, sizeof x->exin_resn);
        memset(x->exin_hl, 0, sizeof x->exin_hl); memset(x->exin_hr, 0, sizeof x->exin_hr);
        x->ext_nodes_cap = x->cut_mincol = x->cut_score = x->mt_cut = 0;
        x->cut_col = x->strip_unknown = x->near_dup = 0;
        x->fill_brk = x->brk_mincol = x->ext_brk = 0;
        memset(&x->sbs, 0, sizeof x->sbs);
        memset(x->fill, 0, sizeof x->fill);
        x->abort = false;
        x->split_max = split_max;
    }

    #pragma omp parallel num_threads(nt)
    {
        BtCtx *x = g_bt_ctx[omp_get_thread_num()];
        int idle = 0;
        for (;;) {
            BtJob j;
            if (bt_job_pop(&j)) { idle = 0; bt_run_job_hg(x, &j); bt_job_done(j.root); continue; }
            /* Claim the next roots, a few at a time, if the window has room. */
            uint32_t r0 = 0, rn = 0;
            bool stop_claims;
            #pragma omp atomic read
            stop_claims = g_bt.abort;
            omp_set_lock(&g_bt.qlock);
            if (!stop_claims && !g_stop && g_bt.next < g_bt.kept
                && g_bt.next < g_bt.cursor + g_bt.win) {
                r0 = g_bt.next;
                rn = BT_CLAIM;
                if (rn > g_bt.kept - r0) rn = g_bt.kept - r0;
                if (rn > g_bt.cursor + g_bt.win - r0) rn = g_bt.cursor + g_bt.win - r0;
                for (uint32_t r = r0; r < r0 + rn; r++) {
                    BtRoot *br = &g_bt.slot[r % g_bt.win];
                    br->node = NULL;
                    br->pending = 1;
                }
                #pragma omp atomic write
                g_bt.next = r0 + rn;
            }
            omp_unset_lock(&g_bt.qlock);
            if (rn) {
                idle = 0;
                for (uint32_t r = r0; r < r0 + rn; r++) {
                    BtJob rj = { .root = r, .k = N, .out = NULL,
                                 .out_slot = &g_bt.slot[r % g_bt.win].node, .nanc = 0 };
                    bt_run_job_hg(x, &rj);
                    bt_job_done(r);
                }
                continue;
            }
            /* Nothing to do: done when every claimed root is written and no
               more will be claimed; otherwise help write, then wait. */
            bt_try_commit();
            uint32_t c, next; size_t qn;
            #pragma omp atomic read
            c = g_bt.cursor;
            #pragma omp atomic read
            next = g_bt.next;
            #pragma omp atomic read
            qn = g_bt.qn;
            #pragma omp atomic read
            stop_claims = g_bt.abort;
            if (qn == 0 && c == next && (next >= g_bt.kept || stop_claims || g_stop)) break;
            if (++idle < 64) sched_yield();
            else { struct timespec ts = { 0, 20000 }; nanosleep(&ts, NULL); }
        }
    }
}

/* Search every row-N candidate (ctx->keep[0..kept), rank order) to the stop row
   and emit what completes it. Fills in the configuration's result. */
static void backtrack_emit(BeamCtx *ctx, const BeamEntry *beam, uint32_t kept,
                           int N, double deadline, BeamResult *res) {
    const int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    if (g_bt_nctx < nt) {
        g_bt_ctx = xrealloc(g_bt_ctx, (size_t)nt * sizeof *g_bt_ctx);
        /* Each thread allocates and zeroes its own context, so first touch puts
           it in the memory of the socket that thread runs on (two-socket
           machines; pair with OMP_PROC_BIND=close OMP_PLACES=cores). */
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
        for (int t = have; t < nt; t++)            /* fewer threads than asked */
            if (!g_bt_ctx[t]) { g_bt_ctx[t] = xmalloc(sizeof(BtCtx)); memset(g_bt_ctx[t], 0, sizeof(BtCtx)); }
        g_bt_nctx = nt;
        omp_init_lock(&g_bt.qlock);
        omp_init_lock(&g_bt.commit);
    }
    const uint32_t win = 1024u + 64u * (uint32_t)nt;
    if (g_bt.win < win) {
        free(g_bt.slot);
        g_bt.slot = xmalloc((size_t)win * sizeof *g_bt.slot);
        g_bt.win = win;
    }
    memset(g_bt.slot, 0, (size_t)g_bt.win * sizeof *g_bt.slot);
    g_bt.ctx = ctx; g_bt.beam = beam; g_bt.N = N; g_bt.kept = kept;
    g_bt.deadline = deadline;
    if (g_unlock_right && g_unlock_row <= (uint32_t)N) beam_init_border(&g_bt.border, g_cur_bottom, g_cur_left);
    const double t0 = omp_get_wtime();
    if (g_mt_B < 100) {                   /* a quarter of the roots, for the cut-off */
        for (int t = 0; t < nt; t++) {
            uint32_t **h = &g_bt_ctx[t]->mt_hist;
            if (!*h) *h = xmalloc(MT_BINS * sizeof **h);
            memset(*h, 0, MT_BINS * sizeof **h);
        }
        g_bt.mt_probe = true;
        bt_search(nt, N);
        g_bt.mt_probe = false;
        g_bt.mt_cutoff = mt_cutoff(nt);
        g_mt_probe_t += omp_get_wtime() - t0;
        memset(g_bt.slot, 0, (size_t)g_bt.win * sizeof *g_bt.slot);
    }
    bt_search(nt, N);

    uint64_t fill[EDGE_LEN + 1] = {0}, nodes = 0, cut_p = 0, cut_c = 0, ecap = 0, cut_m = 0;
    uint64_t cut_col = 0, unknown = 0, near_dup = 0, cut_s = 0, brk = 0, brk_m = 0, ext_b = 0;
    uint64_t exh_cut = 0, mt_cut = 0;
    SbStats sb = { 0 };
    bool aborted = g_bt.abort;
    for (int t = 0; t < nt; t++) {
        BtCtx *x = g_bt_ctx[t];
        const SbStats *s = &x->sbs;
        sb.boards += s->boards; sb.dropped += s->dropped; sb.left += s->left; sb.right += s->right;
        sb.dead[0] += s->dead[0]; sb.dead[1] += s->dead[1];
        sb.both += s->both; sb.tickets += s->tickets; sb.ceiling += s->ceiling; sb.cut += s->cut;
        sb.refills += s->refills; sb.released += s->released; sb.nodes += s->nodes; sb.t += s->t;
        sb.part += s->part; sb.pboards += s->pboards; sb.cells += s->cells;
        sb.wall += s->wall;
        for (int k = 0; k < 4; k++) sb.wh[k] += s->wh[k];
        if (s->refills_max > sb.refills_max) sb.refills_max = s->refills_max;
        for (int b = 0; b < 2; b++)
            for (int r = 0; r <= PUZZLE_SIDE; r++) sb.reach[b][r] += s->reach[b][r];
        nodes += x->nodes; cut_p += x->cut_parity; cut_c += x->cut_corner;
        ecap += x->ext_nodes_cap; cut_m += x->cut_mincol;
        cut_col += x->cut_col; unknown += x->strip_unknown; near_dup += x->near_dup;
        cut_s += x->cut_score; brk += x->fill_brk; brk_m += x->brk_mincol; ext_b += x->ext_brk;
        for (int r = 0; r <= EDGE_LEN; r++) fill[r] += x->fill[r];
        exh_cut += x->cut_exhaust; mt_cut += x->mt_cut;
        for (int r = 0; r <= PUZZLE_SIDE; r++) {
            g_exin.ck_checked[r] += x->exin_ck[r];
            for (int k = 0; k < EXIN_CUTS; k++) g_exin.ck_cut[k][r] += x->exin_cut[k][r];
            g_exin.res_sum[r] += x->exin_res[r]; g_exin.res_n[r] += x->exin_resn[r];
            for (int k = 0; k < EXIN_HB; k++) { g_exin.hl[r][k] += x->exin_hl[r][k]; g_exin.hr[r][k] += x->exin_hr[r][k]; }
        }
        if (x->abort) aborted = true;
    }
    if (g_hinges) hg_config_collect(nt);
    const uint64_t roots = g_bt.next, roots_emitting = g_bt.roots_emitting, emitted = g_bt.emitted;
    /* A budget stop is reported as the budget, not as an interrupted search. */
    const bool budget = bt_budget_spent();
    if (budget) partials_budget_spent();

    const double dt = omp_get_wtime() - t0;
    int deepest = N;
    for (int r = N + 1; r <= (int)g_stop_row; r++) if (fill[r]) deepest = r;
    g_bt_run.roots += roots; g_bt_run.roots_emitting += roots_emitting;
    g_bt_run.nodes += nodes; g_bt_run.cut_parity += cut_p; g_bt_run.cut_corner += cut_c;
    g_bt_run.emitted += emitted; g_bt_run.t += dt;
    g_bt_run.ext_cap += ecap; g_bt_run.cut_mincol += cut_m;
    g_bt_run.dup += g_bt.dup;
    g_bt_run.cfg_found = fill[g_stop_row];
    g_bt_run.cfg_dup = g_bt.dup; g_bt_run.cfg_mincol = cut_m;
    g_bt_run.cut_col += cut_col; g_bt_run.strip_unknown += unknown;
    g_bt_run.near_dup += near_dup; g_bt_run.cfg_near_dup = near_dup;
    g_bt_run.cut_score += cut_s; g_bt_run.cfg_cut_score = cut_s;
    g_bt_run.brk += brk; g_bt_run.cfg_brk = brk; g_bt_run.brk_mincol += brk_m;
    if (g_mt_B < 100) { g_mt_boards += fill[g_stop_row]; g_mt_dropped += mt_cut; }
    for (int r = 0; r <= EDGE_LEN; r++) g_bt_run.fill[r] += fill[r];
    g_sb_run.boards += sb.boards; g_sb_run.dropped += sb.dropped; g_sb_run.left += sb.left;
    g_sb_run.dead[0] += sb.dead[0]; g_sb_run.dead[1] += sb.dead[1];
    g_sb_run.right += sb.right; g_sb_run.both += sb.both; g_sb_run.tickets += sb.tickets;
    g_sb_run.ceiling += sb.ceiling; g_sb_run.cut += sb.cut; g_sb_run.refills += sb.refills;
    g_sb_run.released += sb.released; g_sb_run.nodes += sb.nodes; g_sb_run.t += sb.t;
    g_sb_run.part += sb.part; g_sb_run.pboards += sb.pboards; g_sb_run.cells += sb.cells;
    g_sb_run.wall += sb.wall;
    for (int k = 0; k < 4; k++) g_sb_run.wh[k] += sb.wh[k];
    if (sb.refills_max > g_sb_run.refills_max) g_sb_run.refills_max = sb.refills_max;
    for (int b = 0; b < 2; b++)
        for (int r = 0; r <= PUZZLE_SIDE; r++) g_sb_run.reach[b][r] += sb.reach[b][r];

    if (fill[g_stop_row]) {
        res->row = g_stop_row; res->width = (uint32_t)emitted;
        g_stats.reached_stop++;
    } else if (aborted) {
        res->row = (uint32_t)deepest;
        res->width = (uint32_t)(deepest > N ? fill[deepest] : kept);
    } else {
        res->reason = "extinct";
        res->row = (uint32_t)deepest + 1;
        res->width = (uint32_t)(deepest > N ? fill[deepest] : kept);
        g_stats.extinct_at[deepest + 1]++;
    }
    if (aborted && !budget)
        res->reason = g_stop ? "interrupted" : "time";

    if (g_verbose) {
        printf("[dfs] %s roots=%" PRIu64 " emitting=%" PRIu64 " nodes=%" PRIu64
               " cut_parity=%" PRIu64, g_config_id_str, roots, roots_emitting, nodes, cut_p);
        if (g_corners_on) printf(" cut_corner=%" PRIu64, cut_c);
        if (g_sb_K) printf(" sb_both=%" PRIu64 " sb_tickets=%" PRIu64, sb.both, sb.tickets);
        if (g_cb_C) printf(" cb_full=%" PRIu64 " cb_blocks=%" PRIu64, sb.both, sb.tickets);
        if (top_partials()) printf(" top_partials=%" PRIu64, sb.part);
        if (!alt_ext() && g_extend_nodes) printf(" ext_max=%d", g_bt_run.cfg_ext_max);
        if (mincol_cuts())  printf(" cut_mincol=%" PRIu64, cut_m);
        if (g_unlock_right) printf(" root_repeats=%" PRIu64, g_bt_run.cfg_root_rep);
        if (score_cuts())   printf(" cut_score=%" PRIu64, cut_s);
        if (g_col_check)    printf(" cut_col=%" PRIu64 " unknown=%" PRIu64, cut_col, unknown);
        if (g_exhaust_inner) printf(" cut_exhaust=%" PRIu64, exh_cut);
        if (g_mt_B < 100)   printf(" cut_match=%" PRIu64 " (count under %.2f)", mt_cut,
                                   (double)g_bt.mt_cutoff / MT_BIN);
        if (g_top_dedup)    printf(" near_dups=%" PRIu64, near_dup);
        if (bt_breaks())    printf(" breaks=%" PRIu64 " breaks_below_min_col=%" PRIu64
                                   " ext_breaks=%" PRIu64, brk, brk_m, ext_b);
        printf(" reached");
        for (int r = N + 1; r <= (int)g_stop_row; r++) printf(" r%d:%" PRIu64, r, fill[r]);
        printf(" emitted=%" PRIu64 "%s t=%.2fs\n", emitted,
               aborted && !budget ? " (stopped early)" : "", dt);
        fflush(stdout);
    }
}

/* -- Beam driver ------------------------------------------------------------ */

/* The compact log writes a configuration's [sweep] line in stages, so a long
   backtrack is not silent: the id (at the start of the beam under
   --random_edges; in rotations mode, where the configurations that die in the
   beam collapse into one line, only once the beam has candidates), then what
   the beam handed on, then sweep_report's counts. */
static bool g_sweep_open = false;
static void barren_flush(void);
static void sweep_head(void) {
    if (g_verbose || g_sweep_open) return;
    barren_flush();
    printf("[sweep] %s", g_config_id_str);
    fflush(stdout);
    g_sweep_open = true;
}
static void sweep_beam_done(uint32_t kept) {
    if (g_verbose) return;
    sweep_head();
    printf(" beam: %u %s", kept, g_backtrack_row ? "roots" : "boards");
    if (g_exin_auto) {
        printf(" auto=");
        int k = 0;
        for (uint32_t m = g_exin_mark; m; m &= m - 1, k++)
            printf("%sc%d(%d%%)", k ? "," : "", COLOR_MIN + __builtin_ctz(m), g_exin_auto_pct[k < 2 ? k : 1]);
        if (!g_exin_mark) printf("none");
    }
    printf(" |");
    fflush(stdout);
}

static BeamResult beam_search_config(BeamCtx *ctx, Scratch **scratch,
                                     uint64_t cfg_hash, double deadline) {
    BeamResult res = {0, 1, "stop_row"};
    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    BeamEntry *cur = ctx->beam_a, *nxt = ctx->beam_b;
    beam_init_border(&cur[0], g_cur_bottom, g_cur_left);
    uint32_t beam_n = 1;
    g_beam_unpruned = false;          /* row 1 keeps the one-child economy */
    g_cfg_reached = false;
    memset(ctx->log_n, 0, sizeof ctx->log_n);
    maha_reset_config();
    if (g_aux_on) corner_reset_config();
    if (g_corners_on) (void)tc_config(g_cur_left, cur[0].used);
    g_stats.configs++;
    if (g_exhaust_inner) exin_mark(cfg_hash);
    const uint32_t last_row = gen_stop_row();
    for (int row = 1; (uint32_t)row <= last_row; row++) {
        if (g_stop)                      { res.reason = "interrupted"; break; }
        if (omp_get_wtime() >= deadline) { res.reason = "time";        break; }
        double t_row = omp_get_wtime();

        if (g_aux_on) g_corner_u = corner_unit(row);   /* read by every child */
        expand_row(ctx, cur, beam_n, row, cfg_hash, scratch);
        double t_exp = omp_get_wtime();
        g_stats.t_expand += t_exp - t_row;
        uint64_t pool_n = ctx->pool_n;
        if (pool_n > ctx->pool_cap) pool_n = ctx->pool_cap;
        g_stats.cands_total += pool_n;
        g_stats.row_attempts[row]++;
        g_stats.row_candidates[row] += pool_n;
        if (pool_n == 0) {
            res.reason = "extinct"; res.row = (uint32_t)row;
            g_stats.extinct_at[row]++;
            break;
        }

        /* Under --backtrack_row_factor 0 the backtrack row keeps its candidates
           raw: every one is a root of the exhaustive search, and two roots
           sharing a frontier still differ below it. Every other row, the
           backtrack row included otherwise, deduplicates by frontier. ctx->keep
           drives the emission, so the stop row's emission order IS this
           ranking. */
        const bool bt_row = g_backtrack_row && (uint32_t)row == last_row;
        const bool raw = bt_row && g_bt_factor == 0;
        uint32_t kept = raw ? rank_pool_raw(ctx, pool_n, nt)
                            : dedup_and_rank(ctx, pool_n, nt);
        g_stats.row_retained[row] += kept;
        uint64_t root_rep = 0;
        if (bt_row && g_unlock_right && g_unlock_row <= g_backtrack_row) {
            kept = unique_roots(ctx, cur, kept, row, nt, &root_rep);
            g_bt_run.root_rep += root_rep; g_bt_run.cfg_root_rep = root_rep;
        }
        uint32_t roots = kept;
        if (bt_row && !raw) roots = select_roots(ctx, kept, beam_n, row, cfg_hash);
        g_stats.t_select += omp_get_wtime() - t_exp;
        res.row = (uint32_t)row;
        g_stats.rows_advanced++;

        if (bt_row) {
            res.width = roots;
            g_stats.row_selected[row] += roots;
            if (g_verbose) {
                printf("[beam] %s row=%d cands=%" PRIu64 " %s=%u roots=%u",
                       g_config_id_str, row, pool_n, raw ? "ranked" : "uniq", kept, roots);
                if (g_unlock_right) printf(" root_repeats=%" PRIu64, root_rep);
                printf(" t=%.2fs\n", omp_get_wtime() - t_row);
                fflush(stdout);
            }
            sweep_beam_done(roots);
            g_cfg_reached = true;
            double t0 = omp_get_wtime();
            backtrack_emit(ctx, cur, roots, row, deadline, &res);
            g_stats.t_emit += omp_get_wtime() - t0;
            partials_budget_spent();
            break;
        }
        if ((uint32_t)row == g_stop_row) {
            res.width = kept;
            g_stats.row_selected[row] += kept;
            sweep_beam_done(kept);
            g_cfg_reached = true;
            double t0 = omp_get_wtime();
            emit_stop_row(ctx, cur, kept, row);
            g_stats.t_emit += omp_get_wtime() - t0;
            g_stats.reached_stop++;
            partials_budget_spent();       /* the whole beam is written by now */
            if (g_verbose) {
                double dt = omp_get_wtime() - t_row;
                printf("[beam] %s row=%d cands=%" PRIu64 " ranked=%u emitted<=%u t=%.2fs\n",
                       g_config_id_str, row, pool_n, kept,
                       kept < EMIT_MAX ? kept : EMIT_MAX, dt);
                fflush(stdout);
            }
            break;
        }

        RNG sel_rng = rng_for(cfg_hash, (uint32_t)row, 0xFFFFFFFFu, 1u);
        uint32_t eff_K = beam_eff_K(row);
        g_beam_unpruned = (kept <= eff_K);
        uint32_t n_sel = select_beam(ctx, kept, beam_n, eff_K,
                                     parent_cap_eff(row), g_frac_rand, &sel_rng);
        g_stats.row_selected[row] += n_sel;
        double t0 = omp_get_wtime();
        materialize_beam(ctx, cur, nxt, n_sel, row);
        g_stats.t_mat += omp_get_wtime() - t0;
        BeamEntry *tmp = cur; cur = nxt; nxt = tmp;
        beam_n = n_sel; res.width = beam_n;
        if (g_exin_auto && row == EXIN_AUTO_ROW) {
            exin_auto_mark(cur, beam_n, cfg_hash);
            if (g_verbose) {
                printf("[beam] %s auto marks after row %d:", g_config_id_str, row);
                int k = 0;
                for (uint32_t m = g_exin_mark; m; m &= m - 1, k++)
                    printf(" c%d (%d%% of the beam)", COLOR_MIN + __builtin_ctz(m), g_exin_auto_pct[k < 2 ? k : 1]);
                printf("%s\n", g_exin_mark ? "" : " none eligible");
                fflush(stdout);
            }
        }
        if (g_exhaust_inner && g_exin_mark) {
            double sum = 0.0;
            for (uint32_t b = 0; b < beam_n; b++) {
                double mean; (void)exin_worst(&cur[b], EDGE_LEN, row, &mean); sum += mean;
            }
            g_exin.res_sum[row] += sum; g_exin.res_n[row] += beam_n;
        }

        if (g_verbose) {
            double dt = omp_get_wtime() - t_row;
            /* The row's best score, read from the pool. ctx->srt now carries
               the same number, nothing perturbing the sort key any more. */
            printf("[beam] %s row=%d cands=%" PRIu64 " uniq=%u beam=%u/%u smax=%.2f t=%.2fs (%.0f kc/s)\n",
                   g_config_id_str, row, pool_n, kept, beam_n, eff_K,
                   (double)ctx->pool[ctx->keep[0]].score, dt, (double)pool_n/dt/1e3);
            fflush(stdout);
        }
    }
    return res;
}

/* -- Workspace -------------------------------------------------------------- */

static BeamEntry *alloc_beam(uint64_t K) {
    BeamEntry *p = arena_map((size_t)K * sizeof(BeamEntry));
    int nt = g_nthreads > 0 ? g_nthreads : omp_get_max_threads();
    #pragma omp parallel for schedule(static) num_threads(nt)
    for (uint64_t i = 0; i < K; i++) memset(&p[i], 0, sizeof(BeamEntry));
    return p;
}

static void beam_ctx_alloc(BeamCtx *ctx) {
    const uint64_t KE = (uint64_t)g_beam_width * g_beam_expand;
    const uint32_t per = g_pool_factor < 8 ? 8 : g_pool_factor;
    memset(ctx, 0, sizeof *ctx);
    ctx->pool_cap = KE * (per + 1) + 16384;
    if (ctx->pool_cap > UINT32_MAX)
        fatal("beam_width x beam_expand x pool_factor too large (pool needs 32-bit indices)");
    ctx->pool = arena_map(ctx->pool_cap * sizeof(PoolEntry));
    ctx->sig_sz = 4; while (ctx->sig_sz < (size_t)ctx->pool_cap*2) ctx->sig_sz *= 2;
    ctx->sig_key   = arena_map(ctx->sig_sz * sizeof(uint64_t));
    ctx->sig_score = arena_map(ctx->sig_sz * sizeof(float));
    ctx->sig_idx   = arena_map(ctx->sig_sz * sizeof(uint32_t));
    ctx->keep = xmalloc(ctx->pool_cap * sizeof(uint32_t));
    ctx->srt     = arena_map(ctx->pool_cap * sizeof(SortRec));
    ctx->srt_tmp = arena_map(ctx->pool_cap * sizeof(SortRec));
    ctx->taken = xmalloc(ctx->pool_cap);
    ctx->offspring = xmalloc(KE * sizeof(uint32_t));
    /* select_beam fills up to its target: the row width, or for the roots of
       --backtrack_row_factor M up to M x the width, never more than the pool. */
    uint64_t sel_n = KE;
    if (g_backtrack_row && g_bt_factor > 1)
        sel_n = KE * g_bt_factor < ctx->pool_cap ? KE * g_bt_factor : ctx->pool_cap;
    ctx->sel = xmalloc(sel_n * sizeof(uint32_t));
    ctx->beam_a = alloc_beam(KE);
    ctx->beam_b = alloc_beam(KE);
    double gb = ((double)ctx->pool_cap*(sizeof(PoolEntry)+2*sizeof(SortRec)+sizeof(uint32_t)+1)
                 + (double)ctx->sig_sz*(sizeof(uint64_t)+sizeof(float)+sizeof(uint32_t))
                 + 2.0*(double)KE*sizeof(BeamEntry)
                 + 2.0*(double)KE*sizeof(uint32_t)) / 1e9;
    printf("[init] beam workspace: width=%u expand=%ux@row%u pool_cap=%" PRIu64 " (~%.2f GB), board=%zuB\n",
           g_beam_width, g_beam_expand, g_beam_expand_row, ctx->pool_cap, gb, sizeof(BeamEntry));
    fflush(stdout);
}

/* -- Checkpoint ------------------------------------------------------------- */

static void write_checkpoint(const char *path, uint32_t border_row, uint32_t bi, uint32_t li) {
    FILE *ck = fopen(path, "w");
    if (!ck) return;
    fprintf(ck, "%u %u %u %" PRIu64 "\n", border_row, bi, li, g_solution_idx);
    fclose(ck);
}
static void read_checkpoint(const char *path) {
    FILE *ck = fopen(path, "r");
    if (!ck) return;
    unsigned br=0, bi=0, li=0; unsigned long long sol=0;
    int nf = fscanf(ck, "%u %u %u %llu", &br, &bi, &li, &sol);
    fclose(ck);
    if (nf < 3) { printf("[resume] checkpoint %s unreadable; starting fresh\n", path); return; }
    /* The resumed run keeps the range it was given: it starts at the
       checkpoint's border row and still ends where --start_row + --num_rows
       ends, so a job that owns a slice of the rotations file never spills into
       the next job's rows. A checkpoint outside that slice belongs to another
       run. */
    if (br < g_start_row || br >= g_start_row + g_num_rows)
        fatal("--resume: %s is at border row %u, outside this run's rows %u..%u "
              "(--start_row/--num_rows must be the original run's)",
              path, br, g_start_row, g_start_row + g_num_rows - 1);
    g_num_rows -= br - g_start_row;
    g_start_row = br;
    g_resume_bi = bi;
    g_resume_li = li;
    if (nf >= 4) g_resume_sol_idx = (uint64_t)sol;
    g_resume_active = true;
    printf("[resume] start_row=%u bi=%u li=%u sol_idx=%" PRIu64 "\n",
           g_start_row, g_resume_bi, g_resume_li, g_resume_sol_idx);
}

/* -- --time_limit auto ----------------------------------------------------------
 * The cap learns from the run: K x an upper confidence bound of the median.
 * Among n sorted samples the u-th, u = ceil(n/2 + 0.98 sqrt(n)), lies above the
 * true median with ~97.5% confidence (binomial, normal approximation). With few
 * samples that is a high rank, so the cap tightens as the run learns. The start
 * value (600 s, or a tenth of --wall_time) applies under AC_MIN_N samples, where
 * not even the maximum is such a bound, and stays a ceiling unless K x the
 * median itself exceeds it (a slow machine or setting). Configuration times are
 * heavy-tailed, so no mean or deviation is used. A cut sample is stored at its
 * cap (it took at least that): K x the median sits far above most samples, and
 * if more than half were cut the stored caps would lift the median, so the cap
 * cannot spiral down. Only the last AC_WIN samples count, so the cap follows a
 * drift to the end. */
#define AC_WIN   256
#define AC_MIN_N 6
#define AC_FLOOR 10.0          /* seconds: nothing is cut sooner */
typedef struct {
    double   v[AC_WIN];        /* the last AC_WIN samples (a ring) */
    int      n, head;
    uint64_t seen, cut;        /* samples ever, cut ones among them */
    double   all_s, cut_s;     /* their seconds (the search tracker) */
    double   shown;            /* the cap (or rate) last printed, 0: none */
} AutoCap;
/* The dive batches, each kind a tracker of seconds per queued board. */
enum { AC_SOLID, AC_FILL, AC_WALK, AC_DIVE, AC_BREAK, AC_N };
static const char *const g_ac_name[AC_N] = {
    "solid", "dive of the solid fills", "walk", "dive", "one-break dive" };
static AutoCap g_ac_search, g_ac_dive[AC_N];
static double  g_time_start = 600.0;     /* the cap before AC_MIN_N samples */

static int cmp_dbl(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* The u-th smallest sample (the bound on the median) and, in *med, the median;
   0 under AC_MIN_N samples. */
static double ac_bound(const AutoCap *t, double *med) {
    *med = 0.0;
    if (t->n < AC_MIN_N) return 0.0;
    double s[AC_WIN];
    memcpy(s, t->v, (size_t)t->n * sizeof s[0]);
    qsort(s, (size_t)t->n, sizeof s[0], cmp_dbl);
    int u = (int)ceil(t->n / 2.0 + 0.98 * sqrt((double)t->n));
    if (u > t->n) u = t->n;
    *med = s[(t->n - 1) / 2];
    return s[u - 1];
}

/* The budget of `per` units (1 for a configuration, the queued boards for a
   dive batch): K x the bound per unit, at most the start value or K x the
   median if that is more, at least AC_FLOOR; the start value until the tracker
   has AC_MIN_N samples. */
static double ac_cap(const AutoCap *t, double per) {
    double med;
    const double b = ac_bound(t, &med);
    if (t->n < AC_MIN_N) return g_time_start;
    double c = g_time_K * b * per;
    const double m = g_time_K * med * per;
    const double ceil_ = m > g_time_start ? m : g_time_start;
    if (c > ceil_) c = ceil_;
    return c > AC_FLOOR ? c : AC_FLOOR;
}

static void ac_add(AutoCap *t, double x, bool cut) {
    t->v[t->head] = x;
    t->head = (t->head + 1) % AC_WIN;
    if (t->n < AC_WIN) t->n++;
    t->seen++;
    if (cut) t->cut++;
}

/* True when x (a cap, or a bound per board) moved by more than x1.5 since it
   was last printed, and from AC_MIN_N samples on: a few lines per run. */
static bool ac_moved(AutoCap *t, double x) {
    if (t->n < AC_MIN_N) return false;
    if (t->shown > 0.0 && x < 1.5 * t->shown && 1.5 * x > t->shown) return false;
    t->shown = x;
    return true;
}

/* The deadline of a configuration's beam and search, from its start tc0. */
static double cfg_slice_end(double tc0, double t_start) {
    g_cfg_cap = g_time_auto ? ac_cap(&g_ac_search, 1.0) : g_config_time_sec;
    double e = tc0 + g_cfg_cap;
    if (g_max_wall_sec > 0.0) { const double ge = t_start + g_max_wall_sec; if (ge < e) e = ge; }
    return e;
}

/* After the beam and search of a configuration (before its dives): sample the
   ones that reached the search (beam deaths are another population) and those
   the cap cut, at the cap; a signal or the --wall_time end is no sample. */
static bool g_ac_show = false;     /* the cap moved: cfg_time_show prints it */
static void cfg_time_done(const BeamResult *br, double secs) {
    g_cfg_capped = false;
    if (!g_time_auto || !strcmp(br->reason, "interrupted")) return;
    const bool cut = !strcmp(br->reason, "time");
    if (cut ? secs < g_cfg_cap : !g_cfg_reached) return;
    g_cfg_capped = cut;
    AutoCap *t = &g_ac_search;
    ac_add(t, cut ? g_cfg_cap : secs, cut);
    t->all_s += secs;
    if (cut) t->cut_s += secs;
    if (ac_moved(t, ac_cap(t, 1.0))) g_ac_show = true;
}
/* After the configuration's [sweep] line, which is written in stages. */
static void cfg_time_show(void) {
    if (!g_ac_show) return;
    g_ac_show = false;
    double med;
    const double b = ac_bound(&g_ac_search, &med);
    printf("[time_limit] search cap %.0fs: median %.1fs, upper bound %.1fs (%" PRIu64
           " searches, %" PRIu64 " cut)\n", g_ac_search.shown, med, b, g_ac_search.seen,
           g_ac_search.cut);
    fflush(stdout);
}

/* -- Summary ------------------------------------------------------------------ */

static void print_time_stamp(const char *what, double wall) {
    char buf[64];
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S %Z", &tmv);
    printf("[time] run %s %s", what, buf);
    if (wall >= 0.0) {
        const long w = (long)(wall + 0.5);
        printf(" (wall %ld:%02ld:%02ld)", w / 3600, (w / 60) % 60, w % 60);
    }
    printf("\n");
}

/* --verbose: every detail line of the run, ahead of the short summary. */
static void print_summary_detail(double wall_total, double init_s, double sweep_s) {
    printf("[sum] wall %.1fs = init %.1fs (DB build %.1fs, sort %.1fs) + sweep %.1fs\n",
           wall_total, init_s, g_time_db_build, g_time_db_sort, sweep_s);
    if (g_stats.configs) {
        printf("[sum] configs: %" PRIu64 "  (%.1f s/config, %.1f configs/hour)\n",
               g_stats.configs, sweep_s / (double)g_stats.configs,
               3600.0 * (double)g_stats.configs / (sweep_s > 0 ? sweep_s : 1));
        printf("[sum] rows advanced: %" PRIu64 "   candidates: %" PRIu64 "  (%.2f Mcand/s in expand)\n",
               g_stats.rows_advanced, g_stats.cands_total,
               g_stats.t_expand > 0 ? (double)g_stats.cands_total / g_stats.t_expand / 1e6 : 0.0);
        printf("[sum] time split: expand %.1fs  select %.1fs  materialize %.1fs  emit %.1fs\n",
               g_stats.t_expand, g_stats.t_select, g_stats.t_mat, g_stats.t_emit);
        printf("[sum] extinctions by row:");
        bool any = false;
        for (int r = 1; r <= (int)g_stop_row; r++)
            if (g_stats.extinct_at[r]) { printf("  r%d:%" PRIu64, r, g_stats.extinct_at[r]); any = true; }
        if (!any) printf("  none");
        printf("   reached stop_row: %" PRIu64 "\n", g_stats.reached_stop);
        printf("[sum] row flow (attempts:candidates/retained/selected):");
        for (int r = 1; r <= (int)g_stop_row; r++)
            if (g_stats.row_attempts[r])
                printf("  r%d=%" PRIu64 ":%" PRIu64 "/%" PRIu64 "/%" PRIu64,
                       r, g_stats.row_attempts[r], g_stats.row_candidates[r],
                       g_stats.row_retained[r], g_stats.row_selected[r]);
        printf("\n");
    }
    if (g_backtrack_row && g_bt_run.roots) {
        printf("[sum] backtrack from row %u: roots=%" PRIu64 " roots_with_boards=%" PRIu64
               " nodes=%" PRIu64 " (%.1f Mnodes/s) cut_parity=%" PRIu64,
               g_backtrack_row, g_bt_run.roots, g_bt_run.roots_emitting, g_bt_run.nodes,
               g_bt_run.t > 0 ? (double)g_bt_run.nodes / g_bt_run.t / 1e6 : 0.0,
               g_bt_run.cut_parity);
        if (g_corners_on) printf(" cut_corner=%" PRIu64, g_bt_run.cut_corner);
        printf(" found=%" PRIu64 " time=%.1fs\n", g_bt_run.fill[g_stop_row], g_bt_run.t);
        printf("[sum] backtrack boards completing each row:");
        for (int r = (int)g_backtrack_row + 1; r <= (int)g_stop_row; r++)
            printf("  r%d:%" PRIu64, r, g_bt_run.fill[r]);
        printf("\n");
        if (g_extend_nodes && g_unlock_right) {
            const uint64_t b = g_bt_run.emitted;
            printf("[sum] layered extension (--extend_nodes %lld), over %" PRIu64 " board(s) kept: "
                   "cells mean %.1f, max %d of %d in the band; whole layers mean %.2f, max %d of "
                   "%d; node cap hit %" PRIu64 "\n",
                   ext_nodes_arg(), b, b ? (double)g_bt_run.ext_cells / (double)b : 0.0,
                   g_bt_run.ext_max, g_lx_path[0].n,
                   b ? (double)g_bt_run.ext_cols / (double)b : 0.0, g_bt_run.ext_cols_max,
                   g_lx_path[0].nlayers, g_bt_run.ext_cap);
        } else if (g_extend_nodes && !alt_ext()) {
            const uint64_t b = g_bt_run.emitted;
            const int h = EDGE_LEN - (int)g_stop_row;
            printf("[sum] extension (--extend_nodes %lld), over %" PRIu64 " board(s) kept: "
                   "cells mean %.1f, max %d of %d; whole columns mean %.2f, max %d of %d; "
                   "node cap hit %" PRIu64 "\n",
                   ext_nodes_arg(), b, b ? (double)g_bt_run.ext_cells / (double)b : 0.0,
                   g_bt_run.ext_max, h * EDGE_LEN,
                   b ? (double)g_bt_run.ext_cols / (double)b : 0.0, g_bt_run.ext_cols_max, EDGE_LEN,
                   g_bt_run.ext_cap);
        }
    }
    if (dive_form()) dv_print_summary(wall_total);
    if (g_rsv_boards)
        printf("[sum] reserve at stop row: TOP pieces still free, mean %.2f of %.2f over %" PRIu64
               " board(s) (--lambda_reserve %.3g)\n",
               (double)g_rsv_free_sum / (double)g_rsv_boards,
               (double)g_rsv_marked_sum / (double)g_rsv_boards, g_rsv_boards, g_lambda_reserve);
    if (g_border_stats.bottoms_ranked) {
        printf("[sum] border prefilter: bottom-slots=%" PRIu64
               " no-clue-column=%" PRIu64
               " columns ordinary=%" PRIu64 " clue-compatible=%" PRIu64
               " run=%" PRIu64 " time=%.1fs",
               g_border_stats.bottoms_ranked,
               g_border_stats.bottoms_no_clue_column,
               g_border_stats.columns_ordinary_viable,
               g_border_stats.columns_clue_compatible,
               g_border_stats.columns_run,
               g_border_stats.clue_seconds);
        if (g_border_stats.columns_repeated)
            printf(" repeats=%" PRIu64 " plain-fallbacks=%" PRIu64 " bottoms-left=%" PRIu64,
                   g_border_stats.columns_repeated, g_border_stats.plain_fallbacks,
                   g_border_stats.bottoms_left);
        printf("\n");
    }
    if (g_corners_on) {
        tc_print_summary(g_stop_row, false);
        printf("[sum] corner unit u_row (pooled SD of the rest of the score):");
        for (int r = 1; r <= (int)g_stop_row; r++) {
            double sd = corner_pooled_sd(r);
            if (sd > 0.0) printf("  r%d:%.3f", r, sd);
        }
        printf("\n");
    }
    if (g_lambda_maha != 0.0) {
        /* The measured Mahalanobis spread per row, pooled over the run -- what
           --lambda_Mahalanobis is denominated in. A row below the sample floor
           stood the correction down. */
        printf("[sum] Mahalanobis pooled raw SD by row:");
        bool anysd = false;
        for (int r = 1; r <= (int)g_stop_row; r++) {
            double n = g_maha_pool_n[r];
            if (n < MAHA_MIN_SAMPLES) continue;
            double m = g_maha_pool_sum[r] / n;
            double v = g_maha_pool_sumsq[r] / n - m * m;
            if (!(v > 1e-18)) continue;
            printf("  r%d:%.3f(n=%.0f)", r, sqrt(v), n);
            anysd = true;
        }
        if (!anysd)
            printf("  none measured (every row under the %.0f-sample floor)",
                   MAHA_MIN_SAMPLES);
        printf("\n");
    }
    if (g_clue_debug)
        for (int r = 1; r <= EDGE_LEN; r++)
            if (g_dbg_calls[r])
                printf("[clue] row %2d: parents=%llu sumA=%llu sumB=%llu sumC=%llu\n", r,
                       (unsigned long long)g_dbg_calls[r], (unsigned long long)g_dbg_nA[r],
                       (unsigned long long)g_dbg_nB[r], (unsigned long long)g_dbg_nC[r]);
}

/* "45s", "11m08s", "1h02m03s". */
static const char *fmt_dur(char *b, size_t n, double sec) {
    const long t = (long)(sec + 0.5);
    if (t < 60)        snprintf(b, n, "%lds", t);
    else if (t < 3600) snprintf(b, n, "%ldm%02lds", t / 60, t % 60);
    else               snprintf(b, n, "%ldh%02ldm%02lds", t / 3600, (t / 60) % 60, t % 60);
    return b;
}

/* "12345", "1.2M", "3.4G": counts that stay short. */
static const char *fmt_cnt(char *b, size_t n, uint64_t v) {
    if (v < 1000000ULL)         snprintf(b, n, "%" PRIu64, v);
    else if (v < 1000000000ULL) snprintf(b, n, "%.1fM", (double)v / 1e6);
    else                        snprintf(b, n, "%.2fG", (double)v / 1e9);
    return b;
}

#define SCORE_LINE_MAX 6                  /* values shown on the summary's score lines */

/* "[sum] best boards: 388 row 120, 386 row 7, ... in FILE": where the listed
   boards were written, as the 0-based data row tools/E555_viewer.py --row
   takes. The file is named once when all of them share it. Extensions also
   give their whole columns. */
static void print_top_list(const char *what, const TopList *t, bool ext) {
    if (!t->n) return;
    bool one_file = true;
    for (int i = 1; i < t->n; i++) one_file &= t->r[i].file == t->r[0].file;
    printf("[sum] %s:", what);
    for (int i = 0; i < t->n; i++) {
        const TopRec *r = &t->r[i];
        printf("%s %d", i ? "," : "", r->v);
        if (ext && !g_unlock_right) printf(" (%d cols)", ext_cols_n(r->v, (int)g_stop_row));
        if (!one_file) printf(" %s", g_out_files[r->file]);
        printf(" row %" PRIu64, r->row);
    }
    if (one_file) printf(" in %s", g_out_files[t->r[0].file]);
    printf("\n");
}

/* The run summary: one short line per topic, only those that apply, nothing
   said twice; --verbose prints every detail line first. It ends with the
   written boards by score and where the best are, then, with the extension,
   the same two for its length. */
static void print_summary(double wall_total, double init_s, double sweep_s) {
    char b1[32], b2[32];
    printf("\n================= run summary =================\n");
    if (g_verbose) print_summary_detail(wall_total, init_s, sweep_s);

    const double bt_t = g_backtrack_row ? g_bt_run.t : 0.0;
    const double sl_t = g_solid ? dv_solid_seconds() : 0.0;
    const double dv_t = (g_end_dive ? dv_seconds() : 0.0) + sl_t;
    const double beam_t = sweep_s - bt_t - dv_t > 0.0 ? sweep_s - bt_t - dv_t : 0.0;
    printf("[sum] time: init %s, beam %s", fmt_dur(b1, sizeof b1, init_s), fmt_dur(b2, sizeof b2, beam_t));
    if (g_backtrack_row) printf(", backtrack %s", fmt_dur(b1, sizeof b1, bt_t));
    if (g_solid)         printf(", solid %s", fmt_dur(b1, sizeof b1, sl_t));
    if (g_end_dive)      printf(", dives %s", fmt_dur(b1, sizeof b1, dv_t - sl_t));
    printf("\n");
    if (g_stats.configs) {
        printf("[sum] configs: %" PRIu64 ", %.1f s each; %" PRIu64 " reached row %u",
               g_stats.configs, sweep_s / (double)g_stats.configs, g_stats.reached_stop, g_stop_row);
        bool any = false;
        for (int r = 1; r <= (int)g_stop_row; r++) {
            if (!g_stats.extinct_at[r]) continue;
            printf("%s r%d:%" PRIu64, any ? "" : "; extinct", r, g_stats.extinct_at[r]);
            any = true;
        }
        printf("\n");
    }
    if (g_time_auto) {
        const AutoCap *t = &g_ac_search;
        printf("[sum] time_limit auto: search cap %s at the end; %" PRIu64 " searches, %" PRIu64
               " cut (%.1f%%)", fmt_dur(b1, sizeof b1, ac_cap(t, 1.0)), t->seen, t->cut,
               t->seen ? 100.0 * (double)t->cut / (double)t->seen : 0.0);
        if (t->cut)
            printf(" using %s (%.0f%% of search time)", fmt_dur(b2, sizeof b2, t->cut_s),
                   t->all_s > 0.0 ? 100.0 * t->cut_s / t->all_s : 0.0);
        uint64_t db = 0, dc = 0;
        for (int k = 0; k < AC_N; k++) { db += g_ac_dive[k].seen; dc += g_ac_dive[k].cut; }
        if (db) printf("; dive batches cut %" PRIu64 " of %" PRIu64, dc, db);
        printf("\n");
    }
    if (g_backtrack_row && g_bt_run.roots) {
        printf("[sum] backtrack: %s nodes, %.0f M/s; boards completing", fmt_cnt(b1, sizeof b1, g_bt_run.nodes),
               g_bt_run.t > 0 ? (double)g_bt_run.nodes / g_bt_run.t / 1e6 : 0.0);
        for (int r = (int)g_backtrack_row + 1; r <= (int)g_stop_row; r++)
            printf(" r%d:%s", r, fmt_cnt(b1, sizeof b1, g_bt_run.fill[r]));
        printf("\n");
        if (g_unlock_right) {
            printf("[sum] unlock_right %u,%u: block rows 0..%u x columns 0..%d", g_unlock_right,
                   g_unlock_row, g_stop_row, g_last_inner);
            if (g_unlock_row > 0) printf(" (rows 0..%u whole)", g_unlock_row - 1);
            printf("; %s roots searched, ", fmt_cnt(b1, sizeof b1, g_bt_run.roots));
            printf("%s repeats dropped", fmt_cnt(b1, sizeof b1, g_bt_run.root_rep));
            if (mincol_cuts())
                printf("; %s boards short of layer %u", fmt_cnt(b1, sizeof b1, g_bt_run.cut_mincol),
                       g_unlock_right - g_bt_min_col);
            if (score_cuts())
                printf("; %s boards under --emit_score %d", fmt_cnt(b1, sizeof b1, g_bt_run.cut_score),
                       g_emit_score);
            printf("\n");
        }
        if (g_sb_K) {
            const SbStats *s = &g_sb_run;
            const double nb = s->boards ? (double)s->boards : 1.0;
            printf("[sum] sideburns %d,%d", g_sb_K, g_sb_F);
            if (g_sb_T < PUZZLE_SIDE - 1) printf(" to row %d", g_sb_T);
            printf(": %" PRIu64 " stop-row boards", s->boards);
            printf(", %" PRIu64 " dropped at once (a band that cannot be filled even with pieces "
                   "repeating: left %" PRIu64 ", right %" PRIu64 ")", s->dropped, s->dead[0], s->dead[1]);
            printf("; of the rest, bands completed: left %" PRIu64 ", right %" PRIu64 ", both %" PRIu64,
                   s->left, s->right, s->both);
            if (g_sb_F >= 0)
                printf("; lower re-tilings %.2f per board (max %" PRIu64 " a band), %.2f pieces released",
                       (double)s->refills / nb, s->refills_max, (double)s->released / nb);
            printf("; tickets%s %" PRIu64 " found, %" PRIu64 " written", g_incomplete_top ? " to row 15" : "",
                   s->tickets, g_sb_written);
            if (g_incomplete_top)
                printf("; boards with both bands to row %d and no ticket to row 15: %" PRIu64 " wrote %"
                       PRIu64 " partial tickets", g_sb_T, s->pboards, s->part);
            if (g_solid && g_solid_wall)
                printf("; forced holes 0/1/2/3+: %" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
                       ", %" PRIu64 " cut (>= %d)", s->wh[0], s->wh[1], s->wh[2], s->wh[3],
                       s->wall, g_solid_wall);
            printf("; %.1f s", s->t);
            if (s->cut) printf("; node cap hit %" PRIu64, s->cut);
            if (s->ceiling) printf("; ticket ceiling (%u) hit %" PRIu64, SB_TICKETS_MAX, s->ceiling);
            printf("\n");
            printf("[sum] sideburns: boards whose upper window filled up to row r, left/right:");
            for (int r = (int)g_stop_row; r <= (g_incomplete_top ? PUZZLE_SIDE - 1 : g_sb_T); r++)
                printf("  r%d:%" PRIu64 "/%" PRIu64, r, s->reach[0][r], s->reach[1][r]);
            printf("\n");
        }
        if (g_mt_set) {
            printf("[sum] keep_fillable %d,%d:", g_mt_B, g_mt_T);
            if (g_mt_B < 100)
                printf(" %" PRIu64 " of %" PRIu64 " stop-row boards kept (%.1f%%; cut-offs found in %.1f s)",
                       g_mt_boards - g_mt_dropped, g_mt_boards,
                       g_mt_boards ? 100.0 * (double)(g_mt_boards - g_mt_dropped) / (double)g_mt_boards : 0.0,
                       g_mt_probe_t);
            if (g_mt_T < 100)
                printf("%s %" PRIu64 " of %" PRIu64 " %s solid-searched", g_mt_B < 100 ? ";" : "",
                       g_mt_searched, g_mt_tickets,
                       g_sb_K ? "tickets" : g_cb_C ? "blocks" : "extended boards");
            printf("\n");
        }
        if (g_cb_C) {
            const SbStats *s = &g_sb_run;
            printf("[sum] center_block %d (columns %d..%d): %" PRIu64 " stop-row boards; longest run "
                   "mean %.2f cells; blocks filled up to row r:", g_cb_C, g_cb_c0, g_cb_c1, s->boards,
                   s->boards ? (double)s->cells / (double)s->boards : 0.0);
            uint64_t up = 0;
            for (int r = PUZZLE_SIDE - 1; r > (int)g_stop_row; r--) up += s->reach[0][r];
            for (int r = (int)g_stop_row + 1; r < PUZZLE_SIDE; r++) {
                printf(" r%d:%" PRIu64, r, up);
                up -= s->reach[0][r];
            }
            printf("; complete blocks %" PRIu64 " found on %" PRIu64 " boards, %" PRIu64 " written",
                   s->tickets, s->both, g_sb_written);
            if (g_incomplete_top)
                printf("; partials (rows up to %d complete) %" PRIu64 " found, %zu written", g_cb_R,
                       s->part, g_part_total[PART_TOP]);
            printf("; %.1f s", s->t);
            if (s->cut) printf("; node cap hit %" PRIu64, s->cut);
            if (s->ceiling) printf("; block ceiling (%u) hit %" PRIu64, SB_TICKETS_MAX, s->ceiling);
            printf("\n");
        }
        if (g_col_check) {
            printf("[sum] min_col %u: ", g_bt_min_col);
            printf("column check cut %s partial rows", fmt_cnt(b1, sizeof b1, g_bt_run.cut_col));
            if (g_bt_run.strip_unknown)
                printf(", %s undecided", fmt_cnt(b1, sizeof b1, g_bt_run.strip_unknown));
            printf("\n");
        }
    }
    if (g_corners_on) {
        uint64_t nb, tl0, tr0, both, joint;
        tc_hist_get(&nb, &tl0, &tr0, &both, &joint);
        if (nb) {
            const double pc = 100.0 / (double)nb;
            printf("[sum] corners: TL %.0f%%, TR %.0f%%, both %.0f%%, pair %.0f%%\n",
                   (double)(nb - tl0) * pc, (double)(nb - tr0) * pc, (double)both * pc, (double)joint * pc);
        }
    }
    if (g_rsv_boards)
        printf("[sum] reserve: %.1f of %.0f TOP pieces free\n",
               (double)g_rsv_free_sum / (double)g_rsv_boards,
               (double)g_rsv_marked_sum / (double)g_rsv_boards);
    printf("[sum] boards: found %" PRIu64, g_found_total);
    if (g_backtrack_row && g_bt_run.near_dup) printf(", near-dups %" PRIu64, g_bt_run.near_dup);
    if (g_backtrack_row && g_bt_run.dup)      printf(", repeats %" PRIu64, g_bt_run.dup);
    if (mincol_cuts()) {
        printf(", below min_col %" PRIu64, g_bt_run.cut_mincol);
        /* Under unlock K counts the band columns left open, so 0 is the strictest. */
        if (g_unlock_right) printf(" (min_col %u: band layers 1..%u required)", g_bt_min_col,
                                   g_unlock_right - g_bt_min_col);
    }
    if (score_cuts())                         printf(", below emit_score %" PRIu64, g_bt_run.cut_score);
    if (g_solid)                              printf(", solid-searched %" PRIu64 ", %" PRIu64
                                                     " with >= %d pieces", dv_solid_boards(),
                                                     g_solid_pass_total, g_solid_min);
    if (g_solid_dropped_total)                printf(", %" PRIu64 " dropped at the solid queue cap",
                                                     g_solid_dropped_total);
    if (g_end_dive && !g_solid)               printf(", dived %" PRIu64, dv_boards());
    if (g_undived_total) printf(" (%" PRIu64 " left without a dive: --time_limit or --wall_time)", g_undived_total);
    printf(", written %" PRIu64 "\n", g_written_total);
    if (g_incomplete_top) {
        if (bt_breaks())
            printf("[sum] one-break stop rows: found %" PRIu64 ", below min_col %" PRIu64
                   ", written after the partial dedup %zu, %" PRIu64 " of them with a break "
                   "in the extension\n", g_bt_run.brk, g_bt_run.brk_mincol,
                   g_part_total[PART_BRK], g_bt_run.ext_brk_part);
        if (bt_breaks() && g_end_dive)
            printf("[sum] perfect stop rows with a break in the extension: %" PRIu64 " of %"
                   PRIu64 "\n", g_bt_run.ext_brk_full, g_bt_run.emitted);
        printf("[sum] partials: %zu (", g_partial_total);
        for (int k = 0; k < PART_N; k++)
            if (k != PART_TOP || top_partials())
                printf("%s%s %zu", k ? ", " : "", g_part_name[k], g_part_total[k]);
        printf(")\n");
        if (g_partial_cap)
            printf("[sum] max_partials %" PRIu64 ": %s\n", g_partial_cap,
                   g_partial_dropped ? "reached; the partials found after it were dropped"
                                     : "not reached");
        if ((bt_breaks() || top_partials()) && g_end_dive) {
            printf("[sum] %s boards dived, written %" PRIu64 ":", bt_breaks() ? "one-break" : "partial",
                   g_brk_written);
            int shown = 0;
            for (int sc = DV_EDGES; sc >= 0 && shown < 8; sc--)
                if (g_brk_hist[sc]) { printf(" %d:%" PRIu64, sc, g_brk_hist[sc]); shown++; }
            printf("\n");
        }
    }
    if (g_exhaust) {
        printf("[sum] exhausted colour:");
        int k = 0;
        for (int c = 1; c <= MAX_EDGE_SIDE_COLOR; c++)
            if (g_exhaust_cfgs[c]) printf("%s c%d %" PRIu64, k++ ? "," : "", c, g_exhaust_cfgs[c]);
        if (g_exhaust_cfgs[0]) printf("%s plain %" PRIu64, k ? "," : "", g_exhaust_cfgs[0]);
        printf(" configs\n");
    }
    if (g_exhaust_inner) {
        if (g_exin_auto)
            printf("[sum] exhaust_inner_color auto%u (voted after row %d, lambda %.3f): %" PRIu64
                   " configs marked, mean vote share %.0f%%, %" PRIu64 " not (died by row %d or no "
                   "colour eligible); marked", g_exhaust_inner, EXIN_AUTO_ROW,
                   g_exin_bias ? g_lambda_exin : 0.0, g_exin.auto_marked,
                   g_exin.auto_marked ? 100.0 * g_exin.auto_share / (double)g_exin.auto_marked : 0.0,
                   g_stats.configs - g_exin.auto_marked, EXIN_AUTO_ROW);
        else
            printf("[sum] exhaust_inner_color %u (best of %d left columns, lambda %.3f): marked",
                   g_exhaust_inner, g_random_edges ? g_exin_K : 1, g_exin_bias ? g_lambda_exin : 0.0);
        int k = 0;
        for (int ci = 0; ci < NUM_INNER_COLORS; ci++)
            if (g_exin.marked[ci]) printf("%s c%d %" PRIu64, k++ ? "," : "", COLOR_MIN + ci, g_exin.marked[ci]);
        printf("%s configs; edges left for the right column (D_N):", k ? "" : " none");
        for (int d = 0; d < 5; d++) printf(" %s%d:%" PRIu64, d == 4 ? ">=" : "", d, g_exin.dn[d]);
        if (g_exin.short_marks) printf("; %" PRIu64 " with fewer than N eligible colours", g_exin.short_marks);
        if (g_exin.bw_skipped) printf("; %" PRIu64 " borders skipped (c%d/c%d cannot be used up)", g_exin.bw_skipped, BW_C1, BW_C2);
        printf("; stop-row boards by marked faces left%s:", exin_tolS_on() ? "" : " (no stop-row check)");
        const int kmax = exin_tolS_on() ? g_exin_tolS : EXIN_TOLS_MAX;
        for (int k = 0; k <= kmax; k++)
            printf(" %s%d:%" PRIu64, !exin_tolS_on() && k == kmax ? ">=" : "", k, g_exin.left_s[k]);
        if (g_exin.ck_checked[g_stop_row] && exin_tolS_on()) {      /* of the boards tested at the stop row */
            uint64_t pass = 0;
            for (int k = 0; k <= g_exin_tolS; k++) pass += g_exin.left_s[k];
            printf(" (%.1f%% of the %" PRIu64 " tested pass)",
                   100.0 * (double)pass / (double)g_exin.ck_checked[g_stop_row], g_exin.ck_checked[g_stop_row]);
        }
        printf("\n[sum] exhaust cuts by row (tested: edge fit / carriers / row check / not used up at row %u, "
               "share cut):", g_stop_row);
        for (int r = 1; r <= PUZZLE_SIDE; r++) {
            if (!g_exin.ck_checked[r]) continue;
            uint64_t cut = 0;
            for (int k = 0; k < EXIN_CUTS; k++) cut += g_exin.ck_cut[k][r];
            printf(" r%d %" PRIu64 ": ", r, g_exin.ck_checked[r]);
            printf("%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 " %.0f%%;",
                   g_exin.ck_cut[EXIN_CUT_EDGE][r], g_exin.ck_cut[EXIN_CUT_CARRY][r],
                   g_exin.ck_cut[EXIN_CUT_RES][r], g_exin.ck_cut[EXIN_CUT_EXACT][r],
                   100.0 * (double)cut / (double)g_exin.ck_checked[r]);
        }
        if (g_verbose) {   /* to set ROW:fK / ROW:TOL from: a check at the pXX cuts about 100-XX% */
            for (int h = 0; h < 2; h++) {
                printf("\n[sum] exhaust %s by row (boards reaching the row check; p10 p25 p50 p75 p90):",
                       h ? "residual (worse marked colour)" : "marked faces left");
                for (int r = 1; r <= PUZZLE_SIDE; r++) {
                    const uint64_t *hh = h ? g_exin.hr[r] : g_exin.hl[r];
                    uint64_t n = 0;
                    for (int k = 0; k < EXIN_HB; k++) n += hh[k];
                    if (!n || (h && r >= (int)g_stop_row)) continue;
                    printf(" r%d", r);
                    const double q[5] = { 0.10, 0.25, 0.50, 0.75, 0.90 };
                    for (int j = 0; j < 5; j++) {
                        uint64_t c = 0; int k = 0;
                        while (k < EXIN_HB - 1 && (c += hh[k]) < (uint64_t)(q[j] * (double)n)) k++;
                        printf("%c%d", j ? '/' : ' ', k);
                    }
                    printf(";");
                }
            }
        }
        printf("\n[sum] exhaust residual by row (mean over the marked colours, surviving boards):");
        for (int r = 1; r <= PUZZLE_SIDE; r++)
            if (g_exin.res_n[r]) printf(" r%d %.1f", r, g_exin.res_sum[r] / (double)g_exin.res_n[r]);
        printf("\n");
        if (g_exin_probe) {
            printf("[sum] exhaust probe: of %" PRIu64 " window picks, a skipped conflict-free B with more "
                   "marked faces in %" PRIu64 " (%.1f%%), a skipped C in %" PRIu64 " (%.1f%%)\n",
                   g_exin.probe_A, g_exin.probe_B,
                   g_exin.probe_A ? 100.0 * (double)g_exin.probe_B / (double)g_exin.probe_A : 0.0,
                   g_exin.probe_C, g_exin.probe_A ? 100.0 * (double)g_exin.probe_C / (double)g_exin.probe_A : 0.0);
            printf("[sum] exhaust probe: bonus potential sum Phi, SD by row (x lambda x u_row = score):");
            for (int r = 1; r <= PUZZLE_SIDE; r++) {
                const double n = g_exin.bon_n[r];
                if (n < 2) continue;
                const double m = g_exin.bon_sum[r] / n, v = g_exin.bon_sq[r] / n - m * m;
                printf(" r%d %.2f", r, v > 0 ? sqrt(v) : 0.0);
            }
            printf("\n");
        }
    }
    if (g_prefix[0]) printf("[sum] run prefix: %s -> %s\n", g_prefix, g_out_dir);
    printf("[sum] %s:", g_solid && !g_end_dive ? "solid pieces" : "scores");
    int shown = 0;
    bool more = false;
    uint64_t sn = 0; double ssum = 0.0;
    for (int sc = DV_EDGES; sc >= 0; sc--) {
        const uint64_t n = g_end_dive ? dv_score_count(sc) - g_brk_hist[sc]
                         : g_solid ? dv_solid_count(sc) : g_score_hist[sc];
        if (!n) continue;
        sn += n; ssum += (double)sc * (double)n;
        if (shown == SCORE_LINE_MAX) { more = true; continue; }
        printf("%s%d:%" PRIu64, shown ? "  " : " ", sc, n);
        shown++;
    }
    printf("%s%s (%" PRIu64 " written", shown ? "" : " none", more ? " ..." : "", g_written_total);
    if (sn) printf(", mean %.1f", ssum / (double)sn);
    printf(")\n");
    print_top_list("best boards", &g_top_score, false);
    if (g_backtrack_row && g_extend_nodes && !alt_ext()) {
        const uint64_t b = g_bt_run.emitted;
        printf("[sum] extension: mean %.2f %s, max %d", b ? (double)g_bt_run.ext_cols / (double)b : 0.0,
               g_unlock_right ? "layers" : "cols", g_bt_run.ext_cols_max);
        if (g_bt_run.ext_cap) printf(", node cap hit %" PRIu64, g_bt_run.ext_cap);
        if (g_cap_top && g_bt_run.cap_boards)
            printf(", top cap %.2f cells per board", (double)g_bt_run.cap_cells / (double)g_bt_run.cap_boards);
        if (g_unlock_right) printf("; extended boards by band cells:");
        else printf("; extended boards by cells above row %u:", g_stop_row);
        shown = 0; more = false;
        for (int n = (int)(sizeof g_ext_hist / sizeof g_ext_hist[0]) - 1; n >= 0; n--) {
            if (!g_ext_hist[n]) continue;
            if (shown == SCORE_LINE_MAX) { more = true; break; }
            printf("%s%d:%" PRIu64, shown ? "  " : " ", n, g_ext_hist[n]);
            shown++;
        }
        printf("%s%s\n", shown ? "" : " none", more ? " ..." : "");
        print_top_list("longest extensions", &g_top_ext, true);
    }
    hg_print_summary();
    print_time_stamp("ended", wall_total);
    fflush(stdout);
}

/* -- main ------------------------------------------------------------------- */

/* Finish the configuration's queued stop-row boards and write the kept ones
   now, so a killed run loses at most the configuration in flight. Edge pieces
   keep the side their rotations row deals them, unless edges are free or the
   --backtrack_unlock_right band has given the frame back. */
/* What a dive batch may still write under --max_partials (-1: no cap of its
   own); written is that batch kind's count so far. */
/* What --max_emitted counts under --end_dive: every board the dives wrote,
   or under --max_partials the perfect ones. */
static uint64_t dv_written_budget(void) {
    return g_partial_cap ? dv_written() - g_brk_written : dv_written();
}

static int64_t batch_room(uint64_t cap, uint64_t written) {
    if (!g_partial_cap || !cap) return -1;
    return written >= cap ? 0 : (int64_t)(cap - written);
}

/* Run the queued dive batch (an AC_* kind). Each batch of a configuration gets
   --time_limit from its own start, within --wall_time; under --time_limit auto,
   K x the bound of its kind's seconds per queued board, times its boards, so a
   big batch is not cut for being big. */
static void dive_batch(int kind) {
    AutoCap *a = &g_ac_dive[kind];
    const size_t q = dv_queued();
    const double lim = g_time_auto ? ac_cap(a, (double)q) : g_config_time_sec;
    const double t0 = omp_get_wtime();
    double t = lim > 0.0 ? t0 + lim : 0.0;
    if (g_max_wall_sec > 0.0) {
        const double w = g_t_start + g_max_wall_sec;
        if (t == 0.0 || w < t) t = w;
    }
    dv_set_deadline(t);
    dv_run(g_board_id_str);
    if (!g_time_auto || q == 0 || g_stop) return;
    const bool cut = dv_last_undived() > 0;
    const double secs = omp_get_wtime() - t0;
    if (cut && secs < lim) return;              /* the --wall_time end */
    ac_add(a, (cut ? lim : secs) / (double)q, cut);
    double med;
    const double b = ac_bound(a, &med);
    if (g_verbose && ac_moved(a, b)) {
        printf("[time_limit] %s batches: %g x %.3gs per board, median %.3gs (%" PRIu64
               " batches, %" PRIu64 " cut)\n", g_ac_name[kind], g_time_K, b, med, a->seen, a->cut);
        fflush(stdout);
    }
}

/* --solid: the configuration's boards (stop-row boards and --incomplete_top
   partials, their breaks lifted) get solid dives, the most pieces with no break,
   within --time_limit. Without --end_dive the fills with >= --solid_min pieces
   are written (score = pieces). With it those fills are dived instead, within a
   --time_limit of their own, and then walked over the whole board from the dived
   board (--end_polish kicks, never worse); one row each, at --emit_score, the id
   naming the solid count (_s<K>). */
/* Solid mode is on from dv_init on, so the boards are queued as solid roots
   (breaks lifted, no corner seeds); the chain turns it off for its dives and
   back on at the end. */
static void solid_config(void) {
    const bool by_side = !g_free_edges && !g_random_edges && !g_unlock_right && !g_sb_K;
    dv_frame(by_side);
    dv_keeping(!g_end_dive);
    if (g_mt_T < 100) mt_select();
    dive_batch(AC_SOLID);
    g_dive_cfg_undived = dv_last_undived();
    g_undived_total += g_dive_cfg_undived;
    g_solid_cfg_best = dv_last_best();
    const size_t n = dv_last_boards();
    g_solid_queued = 0;
    g_solid_dropped_total += g_solid_dropped;
    g_solid_cfg_pass = 0;
    if (!g_end_dive) {
        const uint64_t w0 = dv_written();
        dv_flush_max(g_completions_fp, batch_room(g_max_partials, dv_written()));
        g_solid_cfg_pass = dv_written() - w0;
        g_solid_pass_total += g_solid_cfg_pass;
        return;
    }
    uint16_t (*pid)[NUM_PIECES] = xmalloc((n ? n : 1) * sizeof *pid);
    uint8_t  (*rot)[NUM_PIECES] = xmalloc((n ? n : 1) * sizeof *rot);
    int *k = xmalloc((n ? n : 1) * sizeof *k);
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        const int pieces = dv_result(i, pid[m], rot[m]);
        if (pieces < 0 || pieces < g_solid_min) continue;
        k[m++] = pieces;
    }
    dv_solid(false, 0, 0);
    g_solid_cfg_pass = m;
    g_solid_pass_total += m;
    const int polish = g_end_polish;
    if (m && !g_stop) {
        dv_seeding(false);
        dv_set_polish(-1);
        dv_keeping(polish < 0);
        for (size_t i = 0; i < m; i++) {
            DvQueue o = { .solid = k[i] };
            dv_queue(pid[i], rot[i], &o);
        }
        dive_batch(AC_FILL);
        g_dive_cfg_undived += dv_last_undived();
        g_undived_total += dv_last_undived();
        if (polish >= 0) {
            /* Walk each dived board over the whole board, clues in place aside.
               Stopped or out of time, a walk keeps its dived board as it is. */
            size_t nl = 0;
            for (size_t i = 0; i < m; i++) {
                uint16_t ip[NUM_PIECES];
                uint8_t  ir[NUM_PIECES];
                if (dv_result(i, ip, ir) < 0) continue;
                memcpy(pid[nl], ip, sizeof ip);
                memcpy(rot[nl], ir, sizeof ir);
                k[nl++] = k[i];
            }
            dv_set_polish(polish);
            dv_local_search(true);
            dv_keeping(true);
            for (size_t i = 0; i < nl; i++) {
                uint16_t lp[NUM_PIECES];
                uint8_t  lr[NUM_PIECES];
                for (int x = 0; x < NUM_PIECES; x++) {
                    const bool clue = dv_on_clue(x, pid[i][x], rot[i][x]);
                    lp[x] = clue ? pid[i][x] : DV_EMPTY;
                    lr[x] = clue ? rot[i][x] : 0;
                }
                DvQueue o = { .inc_pid = pid[i], .inc_rot = rot[i], .solid = k[i] };
                dv_queue(lp, lr, &o);
            }
            dive_batch(AC_WALK);
            dv_local_search(false);
        }
        dv_flush_max(g_completions_fp, batch_room(g_max_partials, dv_written()));
        g_dive_cfg_best = dv_last_best();
    }
    dv_keeping(true);
    dv_set_polish(polish);
    dv_solid(true, g_solid_min, g_solid);      /* the next configuration's boards */
    free(pid); free(rot); free(k);
}

static void dive_config(void) {
    if (g_solid) { solid_config(); return; }
    dv_frame(!g_free_edges && !g_random_edges && !g_unlock_right && !g_sb_K);
    dive_batch(AC_DIVE);
    g_dive_cfg_undived = dv_last_undived();
    g_undived_total += g_dive_cfg_undived;
    dv_flush_max(g_completions_fp, batch_room(g_max_partials, dv_written() - g_brk_written));
    g_dive_cfg_best = dv_last_best();
    g_brk_cfg_written = 0; g_brk_cfg_best = -1;
    /* --incomplete_top with --backtrack_row: the one-break boards are a batch
       of their own, written to _partial.csv and kept out of the completions
       file's row count and top list. */
    if (!g_brk_qn) return;
    for (size_t k = 0; k < g_brk_qn; k++) {
        const char *slot = g_brk_q + k * DIVE_SLOT_BYTES;
        uint16_t pid[NUM_PIECES];
        memcpy(pid, slot, sizeof pid);
        dv_add(pid, (const uint8_t *)slot + sizeof pid);
    }
    g_brk_qn = 0;
    dv_set_row_hook(brk_row_written);
    dive_batch(AC_BREAK);
    g_dive_cfg_undived += dv_last_undived();
    g_undived_total += dv_last_undived();
    dv_flush(g_partial_fp[PFILE_TWO]);
    dv_set_row_hook(dive_row_written);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Does a left column's window score read the board the right way up?
 *
 * left_window_logfanout claims that rotating the column a quarter-turn CCW turns
 * a vertical 5-strip of col-1 pieces into an ordinary DB chain, so that the
 * strip standing against rows r..r+4 is counted by feeding right[] DOWNWARD.
 * The direction is the whole claim and it fails silently: the database is dense
 * enough that a reversed read still returns a large, plausible-looking number
 * for every column -- just the count of a tuple no column ever presents -- so
 * the ranking would quietly become noise. Hence a check rather than trust.
 *
 * Build a real strip out of the database instead of a board file: decode a
 * record, giving a horizontal chain q0..q4 with q_i.bottom = b_i and
 * q_i.left = q_{i-1}.right. Rotate each piece CW (the inverse turn) and stack
 * them, q0 on top. Then v_i.left = q_i.bottom = b_i and v_i.bottom = q_i.right
 * = q_{i+1}.left = v_{i+1}.top, so the pieces really do stack -- that assertion
 * is what catches a wrong face map. Laying v_i at row r+4-i makes right[r+4-i]
 * = b_i, so a correct downward read must return EXACTLY the cell we decoded
 * from, and the test is that equality rather than a mere non-zero: the database
 * is dense enough (about two thirds of cells occupied, and the fan-out sums 17
 * of them) that almost any 5-tuple of inner colours scores above zero, so "the
 * reversed order also scores" is true and proves nothing. The reversed count is
 * reported only to show the test has teeth -- it is a different tuple, so it
 * should usually differ. The board-level direction is settled independently:
 * on data/synth_solution_480.csv the downward read is a legal chain for 10 of
 * 10 windows of the true left column, the upward read for 0 of 10. */
static void verify_column_rotation(void) {
    if (!getenv("E555_COL_VERIFY")) return;
    RNG r = rng_for(0xC01C01C0u, 0, 0, 0);
    const uint64_t zero[4] = {0,0,0,0};
    int checked = 0, tried = 0, bad = 0, fwd_hit = 0, rev_hit = 0;
    while (checked < 300 && tried < 200000) {
        tried++;
        int la = COLOR_MIN + (int)rng_uniform(&r, DIM_INNER);
        uint8_t b[CHAIN_LEN];
        for (int i = 0; i < CHAIN_LEN; i++) b[i] = (uint8_t)(COLOR_MIN + rng_uniform(&r, DIM_INNER));
        const Cell *c = g_db[INNER_IDX(la)][INNER_IDX(b[0])][INNER_IDX(b[1])]
                            [INNER_IDX(b[2])][INNER_IDX(b[3])][b[4]];
        if (!c || c->n == 0) continue;

        uint32_t w = rec_load(c->rec, 0, g_rec_bytes_inner);
        uint8_t f[CHAIN_LEN]; unpack_inner(w, f, g_lb_bits);
        uint16_t ci[CHAIN_LEN]; uint64_t m[4] = {0,0,0,0};
        if (!decode_inner_chain(f, CHAIN_LEN, la, b, ci, m, zero)) { bad++; continue; }
        checked++;

        /* Turn the chain back a quarter-turn and stand it up, q0 on top. */
        Oriented v[CHAIN_LEN];
        for (int i = 0; i < CHAIN_LEN; i++)
            v[i] = g_cat[cat_index_of(g_cat[ci[i]].piece_id, (uint8_t)((g_cat[ci[i]].rotation + 3) & 3))];
        for (int i = 0; i < CHAIN_LEN; i++)
            if (v[i].left != b[i]) { printf("[colv] FACE MAP: v[%d].left=%u b=%u\n", i, v[i].left, b[i]); bad++; }
        for (int i = 0; i + 1 < CHAIN_LEN; i++)
            if (v[i].bottom != v[i+1].top) { printf("[colv] STACK BREAK at %d\n", i); bad++; }

        /* Lay it against rows 1..5 of a column and score it both ways round. */
        int right[PUZZLE_SIDE], rev[PUZZLE_SIDE];
        memset(right, 0, sizeof right); memset(rev, 0, sizeof rev);
        for (int i = 0; i < CHAIN_LEN; i++) { right[CHAIN_LEN - i] = v[i].left; rev[1 + i] = v[i].left; }
        double want = log1p((double)db_seg_fanout(b[0], b[1], b[2], b[3], b[4]));
        double got  = left_window_logfanout(right, 1);
        if (got == want) fwd_hit++;
        else { printf("[colv] WRONG WINDOW: got %.6f want %.6f\n", got, want); bad++; }
        if (left_window_logfanout(rev, 1) != want) rev_hit++;
    }
    printf("[colv] %d strips: downward %d/%d exact, reversed differs %d/%d, %d error(s)\n",
           checked, fwd_hit, checked, rev_hit, checked, bad);
    if (bad) fatal("column rotation self-check failed");
}

/* E555_SEG_VERIFY=1: assert that the pinned-segment walk with NO pin reproduces
   the database cell for the same key, chain for chain. The walk reads the raw
   (left,bottom) buckets while the cell holds packed records built by a separate
   DFS, so agreeing on both the count and the exact multiset of chains is strong
   evidence the walk enumerates the same object the beam already trusts.
   Only meaningful with clues off: with them on the walk deliberately sees pieces
   the database excludes, so it would legitimately find more. */
static void verify_segment_enumerator(void) {
    if (!getenv("E555_SEG_VERIFY")) return;
    if (g_clue_mask) { printf("[segv] skipped (clues on: the walk sees excluded pieces)\n"); return; }
    enum { CAP = 2048 };
    static uint16_t out[CAP][CHAIN_LEN];
    static uint64_t ha[CAP], hb[CAP];
    RNG r = rng_for(0x5E6C0DE5u, 0, 0, 0);
    const uint64_t zero[4] = {0,0,0,0};
    int checked = 0, tried = 0, bad = 0; uint64_t chains = 0;
    while (checked < 300 && tried < 200000) {
        tried++;
        int la = COLOR_MIN + (int)rng_uniform(&r, DIM_INNER);
        uint8_t b[CHAIN_LEN];
        for (int i = 0; i < CHAIN_LEN; i++) b[i] = (uint8_t)(COLOR_MIN + rng_uniform(&r, DIM_INNER));
        const Cell *c = g_db[INNER_IDX(la)][INNER_IDX(b[0])][INNER_IDX(b[1])]
                            [INNER_IDX(b[2])][INNER_IDX(b[3])][b[4]];
        if (!c || c->n == 0 || c->n > CAP) continue;
        checked++; chains += c->n;
        for (uint32_t j = 0; j < c->n; j++) {
            uint32_t w = rec_load(c->rec, j, g_rec_bytes_inner);
            uint8_t f[CHAIN_LEN]; unpack_inner(w, f, g_lb_bits);
            uint16_t ci[CHAIN_LEN]; uint64_t m[4] = {0,0,0,0};
            if (!decode_inner_chain(f, CHAIN_LEN, la, b, ci, m, zero)) { bad++; break; }
            uint64_t h = 1469598103934665603ULL;
            for (int i = 0; i < CHAIN_LEN; i++) { h ^= ci[i]; h *= 1099511628211ULL; }
            ha[j] = h;
        }
        int n = enumerate_pinned_segment(la, b, CHAIN_LEN, -1, PIN_PIECE, 0, zero, out, CAP);
        if (n != (int)c->n) {
            printf("[segv] COUNT MISMATCH la=%d db=%u walk=%d\n", la, c->n, n); bad++; continue;
        }
        for (int j = 0; j < n; j++) {
            uint64_t h = 1469598103934665603ULL;
            for (int i = 0; i < CHAIN_LEN; i++) { h ^= out[j][i]; h *= 1099511628211ULL; }
            hb[j] = h;
        }
        qsort(ha, (size_t)n, sizeof ha[0], cmp_u64);
        qsort(hb, (size_t)n, sizeof hb[0], cmp_u64);
        if (memcmp(ha, hb, (size_t)n * sizeof ha[0]) != 0) {
            printf("[segv] SET MISMATCH la=%d n=%d\n", la, n); bad++;
        }
    }
    printf("[segv] %d cells, %llu chains: %s\n", checked, (unsigned long long)chains,
           bad ? "MISMATCHES FOUND" : "walk == database, exactly");
    if (bad) fatal("segment enumerator disagrees with the database");
}

/* A time flag's value: seconds, or a number followed by s, m, h or d. */
static double parse_secs(const char *flag, const char *v) {
    char *end;
    const double x = strtod(v, &end);
    double mul = 1.0;
    if (end != v && *end && !end[1]) {
        switch (*end) {
            case 's': mul = 1.0;     end++; break;
            case 'm': mul = 60.0;    end++; break;
            case 'h': mul = 3600.0;  end++; break;
            case 'd': mul = 86400.0; end++; break;
            default: break;
        }
    }
    if (end == v || *end || !(x >= 0.0))
        fatal("%s expects seconds, or a number with s, m, h or d (90, 1.5m, 2h), got '%s'", flag, v);
    return x * mul;
}

static void usage(const char *a0) {
    fprintf(stderr,
"Usage: %s seed.txt rotation.csv [options]\n"
"       %s seed.txt --random_edges [options]\n"
"\n"
"Stage B 5-5-5 beam search. Sweeps (bottom row x left column) configurations of a\n"
"Stage A border (or random borders) and grows each board row by row; boards that\n"
"reach --stop_row go to <out_dir>/beam_completions_<border>_<stop_row>.csv.\n"
"The log's [cmd] line is the full command, every value in force, to replay the run.\n"
"Details of every option: PROJECT_E555.md section 5 (Options table 5.16).\n"
"\n"
"Input / output:\n"
"  --out_dir DIR          output directory (default beam_out)\n"
"  --prefix [NAME]        name every board NAME_<config> (letters, digits, _ . -);\n"
"                         bare: a random 6-character code, reusable with --resume\n"
"  --start_row N          first data row of rotation.csv (default 0)\n"
"  --num_rows N           border rows to sweep (default 0 = all remaining)\n"
"  --db_file PATH         cache of the inner chain database: built once, then mmapped\n"

"\n"
"Borders:\n"
"  --free_edges           any edge piece may end a row on the right (default: only the\n"
"                         border row's own right edges)\n"
"  --random_edges         sample borders from the seed instead of rotation.csv\n"
"                         (implies --free_edges): each bottom and each left column is\n"
"                         the best of 32 random legal chains by fan-out rank; a\n"
"                         (bottom, column) pair never runs twice. --start_row,\n"
"                         --num_rows, --top_bottoms and --resume do not apply\n"
"  --samples N            --random_edges: bottoms to try (default 1; 0 = until\n"
"                         --wall_time/--max_emitted); --top_columns columns each\n"
"  --exhaust_border_color --random_edges: each border uses up one frame colour (drawn\n"
"                         per bottom) on the bottom row and column 0 rows 1..stop_row;\n"
"                         after 4 failed colours the bottom is a plain one\n"
"  --BL N --BR N --TL N --TR N\n"
"                         --random_edges: pin a corner piece (0..255); 3 pinned force\n"
"                         the 4th\n"
"\n"
"Beam and search:\n"
"  --beam_width K         boards kept per row (default 2000)\n"
"  --stop_row R           last row filled, 1..13 (default 10)\n"
"  --backtrack_row N      beam to row N, then search each root exhaustively, cell by\n"
"                         cell, to the stop row; every stop-row board is kept (default\n"
"                         6 when the stop row is above it; 0 = off)\n"
"  --backtrack_row_factor M\n"
"                         roots = the best M x width boards of row N; 0 = every\n"
"                         candidate, raw (default 5)\n"
"  --root_with_Maha       rank those roots with the Mahalanobis correction too\n"
"                         (default: closure and lookahead only)\n"
"  --extend_nodes N       with --backtrack_row: extend each stop-row board column by\n"
"                         column over rows stop+1..14, N nodes at most (default\n"
"                         100000; 0 = off; < 0 = no limit)\n"
"  --cap_top [N]          the extension also places the top-left border, so every\n"
"                         filled row-14 cell is closed above (default 1; 0 = off)\n"
"  --backtrack_min_col K  write only boards whose extension fills columns 1..K whole;\n"
"                         the search prunes what cannot (default 3; 0 = off)\n"
"  --no_top_dedup         keep stop-row boards that nearly repeat the previous one\n"
"  --sideburns K[,F]      instead of the extension: complete columns 0..K-1 and\n"
"                         16-K..15 (K = 2..7) of every stop-row board up to row 15,\n"
"                         re-tiling their rows 0..F (default the backtrack row; -1 =\n"
"                         none) for pieces; one board per distinct open centre;\n"
"                         --extend_nodes is its budget per board (default 10000000)\n"
"  --sideburns_top T      fill the --sideburns bands only up to row T (above\n"
"                         --stop_row; default 15): 14 leaves row 15 and its corners\n"
"                         open, their pieces free, for the dives; with\n"
"                         --incomplete_top the tickets go to row 15 and T (default\n"
"                         14) is the partials' row\n"
"  --keep_fillable [B[,T]] keep only the backtracker's boards whose open hole looks\n"
"                         most fillable, by how many ways its colours can still be\n"
"                         matched: the best B%% of each configuration's stop-row\n"
"                         boards get their extension, --sideburns bands or\n"
"                         --center_block, the best T%% of the boards that makes the\n"
"                         solid search. Bare = 50,30; B alone = search them all; 100 =\n"
"                         keep all (default: off). Not with --incomplete_top\n"
"  --center_block C[,R]   instead of the extension: fill the C centre columns\n"
"                         (8-ceil(C/2)..7+floor(C/2), C = 2..14) of every stop-row\n"
"                         board up to row 15, row by row; every distinct complete\n"
"                         block is written; with --incomplete_top a board without one\n"
"                         goes to <...>_partial.csv at its longest run if that\n"
"                         completes row R (default 13); --extend_nodes is its budget\n"
"                         per board (default 10000000)\n"
"  --emit_hinges N        count the rows the search accepts above each of its rows\n"
"                         and write the best of every N configurations per row to\n"
"                         beam_hinges_<stop_row>.csv, the run's best to\n"
"                         beam_hinges_<stop_row>_best.csv (default 0 = off)\n"
"  --backtrack_unlock_right H[,R]\n"
"                         leave the right H columns (2..13) of rows R..S and the\n"
"                         top as a band grown by the extension (default 0 = off;\n"
"                         R defaults to the backtrack row + 1, so no beam piece is\n"
"                         given back; 0 = every row; not with --lambda_corners,\n"
"                         --free_top_clue, --cap_top). With\n"
"                         --exhaust_inner_color: 3x the left columns, and the\n"
"                         marked edges left to the band count against S:k;\n"
"                         --blackwood's schedule holds on the beam rows only\n"
"  --incomplete_top       also write stop-row boards with only two segments, or only\n"
"                         segment B, of the stop row (<...>_partial*.csv); with\n"
"                         --backtrack_row: stop rows with exactly one break in\n"
"                         columns K+1..15, or 1..W under --backtrack_unlock_right\n"
"                         (<...>_partial.csv, dived on their own under --end_dive),\n"
"                         and their extension searched again past column K (or the\n"
"                         layers K asks for) with one break (every board's, under\n"
"                         --end_dive); under --sideburns or --center_block: boards\n"
"                         whose top is filled only in part; see --max_partials\n"
"  --beam_expand E        width multiplier late in the search (default 1)\n"
"  --beam_expand_row R    row with the full E x K width (default 7)\n"
"\n"
"Using colours up (PROJECT_E555.md 5.9):\n"
"  --exhaust_inner_color N\n"
"                         use N inner colours up, inner and edge pieces, by the stop\n"
"                         row (1..8; default 0 = off). Marked per border: the N least\n"
"                         likely by chance to have so many edges on the bottom and\n"
"                         left; --random_edges keeps the best of (N+1)^3 left columns\n"
"                         (x2 with --exhaust_border_color). Exact cuts drop boards\n"
"                         that can no longer make it. auto1 / auto2: no marks from the\n"
"                         border; after row 4 the beam votes for the 1 or 2 colours\n"
"                         its boards have the fewest faces of left (default soft check\n"
"                         8:10,S:4 / 8:14,S:13; needs the beam past row 4)\n"
"  --lambda_exhaust_inner F\n"
"                         bias toward the marked colours, in row score SDs per face\n"
"                         (default 0.15; 0 = off)\n"
"  --exhaust_check ROW:TOL|ROW:fK[,...] | none\n"
"                         up to 16 entries. ROW:TOL (rows below S): the worse marked\n"
"                         colour's residual (faces beyond the frame's needs) at most\n"
"                         TOL. ROW:fK: at most K marked faces left after ROW. S:K: at\n"
"                         most K marked faces left at the stop row (0 = exact).\n"
"                         Defaults S-1:6,S:4N (auto1 8:10,S:4; auto2 8:14,S:13;\n"
"                         --blackwood a ramp, see the [cmd] line). Given, it replaces\n"
"                         every default: rows not listed, the stop row too, are not\n"
"                         checked. --verbose prints each row's share cut and the\n"
"                         spread of both measures, to set them from\n"
"  --blackwood            preset after Joshua Blackwood's solver: marks c14 and c22,\n"
"                         a ramp of faces-left checks from row 2 (ROW:fK), and\n"
"                         sets --exhaust_border_color --stop_row 10\n"
"                         --backtrack_min_col 3 --no_top_dedup --end_dive 5000\n"
"                         --end_polish 6000 --parent_cap 16 (with --backtrack_unlock_right\n"
"                         not min_col and the dives); explicit flags win. Needs\n"
"                         --random_edges\n"
"\n"
"Scoring:\n"
"  --lambda_J F           weight of the closure term, the primary colour objective\n"
"                         (default 3.0; 0 = off)\n"
"  --lambda_Mahalanobis F weight of the piece-structure correction, in row score SDs\n"
"                         (default 2.0; 0 = off)\n"
"  --lambda_corners [F]   top-corner supply: score children by the corner blocks\n"
"                         still buildable (bare = 0.5; default 0 = off). Needs a\n"
"                         rotations file and --stop_row <= 12\n"
"  --lambda_reserve F     penalty per Stage A double-decker TOP reserve piece placed\n"
"                         (default 0 = off; not with --random_edges)\n"
"\n"
"Clues:\n"
"  --clue_center          pin the centre clue (piece 138; the default)\n"
"  --no_clue_center       leave the centre clue free (a --db_file cache is per clue\n"
"                         setting)\n"
"  --clue_corners         pin the two row-2 corner clues; the row-13 pair is reserved\n"
"  --free_top_clue        with --clue_corners and --backtrack_row: the extension may\n"
"                         place the top-left clue anywhere; the top-right one is left\n"
"                         to the dives\n"
"  --pin_clue N           search one clue frame: 1..4 = centre clue at (7,7) (7,8)\n"
"                         (8,8) (8,7); 0 = all four (default). Implies --clue_center\n"
"\n"
"Finishing boards:\n"
"  --end_dive [M]         complete every stop-row board with M greedy dives that allow\n"
"                         breaks (M/10 + 20, then cross-entropy rounds on the promising\n"
"                         ones) and write the best (bare = 10000; default off)\n"
"  --end_polish R         with --end_dive: hill-climb the best dives, then R\n"
"                         kick-and-polish rounds (0 = polish only; default off)\n"
"  --emit_score S         edges (of 480) a dived board needs to be written (default\n"
"                         450 with --end_dive, else 0)\n"
"  --solid [M]            the most pieces with no break: every stop-row board (and\n"
"                         --incomplete_top partial), its breaks lifted, gets M dives\n"
"                         that leave holes instead of breaks, its 4 best then walked\n"
"                         by window refills; only fills with >= --solid_min pieces\n"
"                         are written (score = pieces), or with --end_dive dived and\n"
"                         written by edges, ids tagged _s<pieces> (bare = 500)\n"
"  --solid_min K          pieces a --solid fill needs (default 246; 245 with --end_dive)\n"
"  --solid_wall_holes N   --sideburns with --solid: cut a ticket whose open cells'\n"
"                         walls force N or more holes (default 3; 0 = off)\n"
"                         Under --solid: a bare --end_dive is 1000 dives, and\n"
"                         --end_polish R (default 3000; 0 = climb only) walks each\n"
"                         dived board over the whole board, R kicks, never worse\n"
"  --corner_seeds N       with --end_dive and --lambda_corners: also dive N copies\n"
"                         with a top corner block fixed (default 4)\n"
"\n"
"Selection and expansion:\n"
"  --frac_rand F          share of each row chosen at random (default 0)\n"
"  --parent_cap N         children per parent in the score-chosen part; doubled from\n"
"                         beam_expand_row-1 (default 4, 16 with --blackwood;\n"
"                         0 = uncapped)\n"
"  --pool_factor N        candidate pool, in multiples of beam_width (default 150)\n"
"  --bc_window nB,nC      while the beam is full: score up to nB B chains x nC C\n"
"                         chains per segment-A record and keep the best (default 8,8)\n"
"  --bc_window_accept F   keep the window's best child with probability F, else the\n"
"                         second best (default 0.9); the row that makes the\n"
"                         backtracker's roots always keeps the best\n"

"\n"
"Sweep control:\n"
"  --top_bottoms N        bottoms per border row, best first (<1 = all; default 10)\n"
"  --top_columns N        left columns per bottom, ranked for that bottom (<1 = all;\n"
"                         default 5)\n"
"  --tau_bottoms T        sample the bottoms with probability ~ exp(rank/T) instead\n"
"                         of the greedy head (0.1 mild, 2 near uniform; default 0)\n"
"  --tau_columns T        the same for the left columns (default 0)\n"
"  --bail_columns N       leave a bottom after N columns in a row emit nothing\n"
"                         (default 0 = never)\n"
"  --time_limit T         per-configuration time budget (default 600); T is seconds,\n"
"                         or a number with s, m, h or d: 90, 90s, 1.5m, 2h, 1d;\n"
"                         auto[,K]: K (3) x the running median search, learned\n"
"                         by the run (dive batches: per board)\n"
"  --wall_time T          total time budget, as --time_limit (default 0 = unlimited)\n"
"  --max_emitted N        stop after N written boards (the configuration in flight\n"
"                         finishes; under --end_dive, dived boards written); with\n"
"                         --max_partials, perfect boards only (default 2000000;\n"
"                         0 = no cap)\n"
"  --max_partials N       write at most N --incomplete_top partials (the run goes\n"
"                         on; under --end_dive, dive the first N one-break boards);\n"
"                         default 2000000 with --incomplete_top; 0: no cap of their\n"
"                         own, --max_emitted counts them\n"
"  --resume               continue from <out_dir>/sweep_checkpoint.txt (same\n"
"                         --start_row/--num_rows). SIGINT/SIGTERM finish the current\n"
"                         configuration; a second signal kills\n"
"\n"
"Misc:\n"
"  --threads N            OpenMP threads (default: all cores)\n"
"  --rng_seed S           RNG seed (default: clock + pid; 0 is a valid seed)\n"
"  --verbose              per-row [beam], every [sweep], [rank]/[bail], [dfs]/[dive]\n"
"  --print_cmd            accepted and ignored: the [cmd] line is always printed\n"
"  --help                 this text\n", a0, a0);
}

/* -- The [cmd] line -----------------------------------------------------------
 * The whole invocation, printed at the start of every run: each flag carries
 * the value the run uses, whether it came from the command line or from a
 * default, so the line replays the run whatever the defaults are later.
 *
 * Grouped in the order of a run: borders and the sweep over them, clues, the
 * beam and the search, the top of the board, colours, score, selection, the
 * finish, budget, then threads, seed and files. A flag that has no effect in
 * this run (one implied by another, or inert without its parent flag) is left
 * out; every other value is printed, defaults included.
 *
 * Every flag the parser accepts must appear here. tests/check_script_flags.py
 * enforces that, because a hand-written printer drifts from its parser within
 * about two commits. */
static void print_cmd(const char *a0, const char *seed_path, const char *csv_path,
                      bool resume) {
    /* --print_cmd is accepted, so old scripts still run, and never printed:
       it changes nothing. */
    static const char *corner[4] = { "--BL", "--BR", "--TL", "--TR" };
    const bool col_ext = g_backtrack_row && g_extend_nodes && !g_unlock_right && !alt_ext();
    printf("[cmd] %s %s", a0, seed_path);
    if (csv_path) printf(" %s", csv_path);
    /* borders and the sweep over them (--random_edges implies --free_edges,
       and --top_bottoms ranks a rotations file's bottoms only) */
    if (g_random_edges) printf(" --random_edges --samples %u", g_samples);
    else {
        printf(" --start_row %u --num_rows %u --top_bottoms %ld", g_start_row, g_num_rows, g_top_bottoms);
        if (g_free_edges) printf(" --free_edges");
    }
    if (g_exhaust) printf(" --exhaust_border_color");
    for (int k = 0; k < 4; k++)
        if (g_fixed_corner_pid[k] >= 0) printf(" %s %d", corner[k], g_fixed_corner_pid[k]);
    printf(" --top_columns %ld --tau_bottoms %g --tau_columns %g --bail_columns %u",
           g_top_columns, g_tau_bottoms, g_tau_columns, g_bail_columns);
    /* clues (--pin_clue turns the centre clue on itself) */
    printf("%s", (g_clue_mask & CLUE_CENTER) ? " --clue_center" : " --no_clue_center");
    if (g_clue_mask & CLUE_CORNERS) printf(" --clue_corners");
    if (g_pin_clue)      printf(" --pin_clue %d", g_pin_clue);
    if (g_free_top_clue) printf(" --free_top_clue");
    /* the beam and the search */
    printf(" --beam_width %u --beam_expand %u", g_beam_width, g_beam_expand);
    if (g_beam_expand > 1) printf(" --beam_expand_row %u", g_beam_expand_row);
    printf(" --stop_row %u", g_stop_row);
    if (g_backtrack_row) {
        printf(" --backtrack_row %u --backtrack_row_factor %u", g_backtrack_row, g_bt_factor);
        if (g_root_maha) printf(" --root_with_Maha");
        printf(" --extend_nodes %lld", ext_nodes_arg());
    } else if (g_stop_row > DEF_BT_ROW) printf(" --backtrack_row 0");
    /* the top of the board */
    if (col_ext) printf(" --cap_top %d", g_cap_top ? 1 : 0);
    if (g_bt_min_col || g_unlock_right || col_ext) printf(" --backtrack_min_col %u", g_bt_min_col);
    if (g_backtrack_row && !g_top_dedup && !g_cb_C) printf(" --no_top_dedup");
    if (g_sb_K) {
        printf(" --sideburns %d,%d", g_sb_K, g_sb_F);
        if (g_sb_T < PUZZLE_SIDE - 1) printf(" --sideburns_top %d", g_sb_T);
    }
    if (g_cb_C)          printf(" --center_block %d,%d", g_cb_C, g_cb_R);
    if (g_mt_set)        printf(" --keep_fillable %d,%d", g_mt_B, g_mt_T);
    if (g_unlock_right)  printf(" --backtrack_unlock_right %u,%u", g_unlock_right, g_unlock_row);
    if (g_incomplete_top) printf(" --incomplete_top");
    if (g_hinges)        printf(" --emit_hinges %u", g_hinges);
    /* colours */
    if (g_blackwood) printf(" --blackwood");
    if (g_exhaust_inner) {
        printf(" --exhaust_inner_color %s%u --lambda_exhaust_inner %g --exhaust_check ",
               g_exin_auto ? "auto" : "", g_exhaust_inner, g_lambda_exin);
        int k = 0;
        for (int r = 1; r <= PUZZLE_SIDE; r++)
            if (g_exin_tol[r] >= 0) printf("%s%d:%s%d", k++ ? "," : "", r, g_exin_f[r] ? "f" : "", g_exin_tol[r]);
        if (!k) printf("none");
    }
    /* score */
    printf(" --lambda_J %g --lambda_Mahalanobis %g", g_lambda_J, g_lambda_maha);
    if (g_lambda_corners > 0.0) printf(" --lambda_corners %g", g_lambda_corners);
    if (g_lambda_reserve > 0.0) printf(" --lambda_reserve %g", g_lambda_reserve);
    /* selection (the window's second best needs a window of two) */
    printf(" --pool_factor %u --bc_window %u,%u", g_pool_factor, g_bc_nB, g_bc_nC);
    if (g_bc_nB * g_bc_nC > 1) printf(" --bc_window_accept %g", g_bc_accept);
    printf(" --parent_cap %u --frac_rand %g", g_parent_cap, g_frac_rand);
    /* the finish (no corner seeds under --solid) */
    if (g_solid) printf(" --solid %u --solid_min %d", g_solid, g_solid_min);
    if (g_solid && g_sb_K) printf(" --solid_wall_holes %d", g_solid_wall);
    if (g_end_dive) {
        printf(" --end_dive %u", g_end_dive);
        if (g_end_polish >= 0) printf(" --end_polish %d", g_end_polish);
    }
    if (g_end_dive || score_cuts()) printf(" --emit_score %d", g_emit_score);
    if (g_end_dive && g_corners_on && !g_solid) printf(" --corner_seeds %d", g_corner_seeds);
    /* budget */
    if (!g_time_auto)               printf(" --time_limit %g", g_config_time_sec);
    else if (g_time_K == DEF_TIME_K) printf(" --time_limit auto");
    else                            printf(" --time_limit auto,%g", g_time_K);
    printf(" --wall_time %g --max_emitted %" PRIu64, g_max_wall_sec, g_max_partials);
    if (g_incomplete_top) printf(" --max_partials %" PRIu64, g_partial_cap);
    /* threads, seed and files */
    printf(" --threads %d --rng_seed %" PRIu64 " --out_dir %s", g_nthreads, g_master_seed, g_out_dir);
    if (g_prefix[0])     printf(" --prefix %s", g_prefix);
    if (g_db_file)       printf(" --db_file %s", g_db_file);
    if (resume)          printf(" --resume");
    if (g_verbose)       printf(" --verbose");
    printf("\n");
}

/* -- The [sweep] line, and the run-length collapse behind it ----------------- */
/* One configuration used to print 130 characters of mostly zeros whether or not
   it found anything, and a sweep that loses a whole CLASS of columns at one row
   prints hundreds of those in a row: in one clued production log, 474 of 653
   lines were byte-identical but for the column index. So a configuration that
   emitted nothing prints only what is not trivially zero, and consecutive
   barren ones that died the same way under the same bottom collapse into one
   counted line.
 
   The first of a run always prints in full, and a run is flushed once its
   configurations have cost SWEEP_QUIET_SEC between them, so a slow sequence of
   identical deaths still reports progress rather than going silent.
 
   `filled` and `died` are separate fields because one number cannot be both.
   res.row is the last row COMPLETED for stop_row, time and interrupted, and the
   row that FAILED for an extinction -- where res.width is then the width the
   beam carried into that row, not a width it ever reached. Printing both under
   one name is what made "row=11 width=1292" read as though row 11 held 1292
   boards, when row 11 held none and 1292 is what row 10 handed it. */
#define SWEEP_QUIET_SEC 30.0
static char     g_sw_group[64] = "";   /* the bottom whose columns are pending */
static char     g_sw_key[96]   = "";   /* how they died; identical or no run   */
static bool     g_sw_armed = false;    /* a run is open, even at zero suppressed */
static long     g_sw_first = -1, g_sw_last = -1;   /* the SUPPRESSED span      */
static uint32_t g_sw_n     = 0;        /* suppressed since the printed one     */
static double   g_sw_wall  = 0.0;      /* their combined wall time             */
/* Compact log: the run of consecutive barren configurations (nothing found,
   ordinary end) of one bottom, printed as one line when the run ends. */
static char     g_cb_group[64] = "";
static long     g_cb_first = -1, g_cb_last = -1;
static uint32_t g_cb_n = 0;
static double   g_cb_wall = 0.0;
static uint32_t g_cb_died[EDGE_LEN + 2];
static uint32_t g_cb_skipped;                 /* of them, skipped (--exhaust_inner_color) */

/* Does any enabled orientation pin something on this row? A row is pinned by a
   clue ON it and, one row earlier, by the colour that clue will sit on -- which
   is why --clue_corners bites at row 1, two rows below the cells it names. */
static bool clue_row_pinned(int row) {
    if (!g_clue_mask) return false;
    for (int o = 0; o < 4; o++) {
        if (!(g_clue_orients & (1u << o))) continue;
        int pi[3], pk[3]; uint16_t pv[3];
        if (clue_pins_for(row, o, pi, pk, pv)) return true;
    }
    return false;
}

/* reason=, with the one qualifier that explains an otherwise baffling death. */
static const char *sweep_reason(const BeamResult *br) {
    static char buf[64];
    if (strcmp(br->reason, "extinct") || !clue_row_pinned((int)br->row))
        return br->reason;
    snprintf(buf, sizeof buf, "%s(clue_row)", br->reason);
    return buf;
}

/* This configuration's boards: found at the stop row (the backtracker's
   completions, or the beam's unique stop-row boards) and written to the CSV
   (under --end_dive, the dived boards kept at >= --emit_score), with the run
   totals of both. Set after the configuration's dives by cfg_count_written. */
static void cfg_count_written(uint64_t dv_written_before) {
    g_cfg_found   = g_backtrack_row ? g_bt_run.cfg_found : (uint64_t)g_emit_count;
    g_cfg_written = dive_form() ? dv_written() - dv_written_before - g_brk_cfg_written
                                : (uint64_t)g_emit_count;
    g_found_total += g_cfg_found; g_written_total += g_cfg_written;
}

static void barren_flush(void) {
    if (!g_cb_n) return;
    if (g_cb_n == 1) printf("[sweep] %sl%ld found=0", g_cb_group, g_cb_first);
    else printf("[sweep] %sl%ld-l%ld x%u found=0", g_cb_group, g_cb_first, g_cb_last, g_cb_n);
    if (g_cb_skipped < g_cb_n) printf(" died");
    for (int r = 0; r < EDGE_LEN + 2; r++)
        if (g_cb_died[r]) printf(" r%d:%u", r, g_cb_died[r]);
    if (g_cb_skipped) printf(" skipped:%u", g_cb_skipped);
    printf(" wall=%.1fs\n", g_cb_wall);
    fflush(stdout);
    g_cb_group[0] = '\0'; g_cb_first = g_cb_last = -1; g_cb_n = 0; g_cb_wall = 0.0;
    memset(g_cb_died, 0, sizeof g_cb_died);
    g_cb_skipped = 0;
}

static void sweep_flush(void) {
    if (!g_verbose) {
        barren_flush();
        g_sw_group[0] = g_sw_key[0] = '\0';
        g_sw_armed = false; g_sw_first = g_sw_last = -1; g_sw_n = 0; g_sw_wall = 0.0;
        return;
    }
    if (g_sw_n == 1)                    /* one held back is not worth a range */
        printf("[sweep] %sl%ld %s wall=%.1fs\n",
               g_sw_group, g_sw_first, g_sw_key, g_sw_wall);
    else if (g_sw_n > 1)
        printf("[sweep] %sl%ld-l%ld x%u %s wall=%.1fs\n",
               g_sw_group, g_sw_first, g_sw_last, g_sw_n, g_sw_key, g_sw_wall);
    if (g_sw_n) fflush(stdout);
    g_sw_group[0] = g_sw_key[0] = '\0';
    g_sw_armed = false; g_sw_first = g_sw_last = -1; g_sw_n = 0; g_sw_wall = 0.0;
}

/* Report one finished configuration. `group` is the id without its column
   suffix ("r0b0", "rndb0"), `li` that suffix, so a collapsed run can name the
   span it covers. */
static void sweep_report(const char *group, long li, const BeamResult *br, double wall) {
    /* --exhaust_inner_color: a configuration whose frame cannot use up N
       colours was not searched (beam_search_config). */
    const bool skipped = !strcmp(br->reason, "skipped");
    const bool filled = strcmp(br->reason, "extinct") != 0 && !skipped;
    char key[96];
    snprintf(key, sizeof key, "%s=%u width=%u reason=%s",
             filled ? "filled" : "died", br->row, br->width, sweep_reason(br));

    if (!g_verbose) {
        /* Compact log: a line for configurations that found boards or
           two-segment partials, or ended for an unusual reason; the barren
           rest of a bottom collapse into one line per run of them, with the
           rows they died at. Every count is this configuration's (or the
           run's); run totals are in the summary. */
        const size_t strong_partials = g_part_count[PART_AB]
                                     + g_part_count[PART_AC]
                                     + g_part_count[PART_BC]
                                     + g_part_count[PART_BRK];
        const bool productive = g_cfg_found != 0 || strong_partials != 0;
        const bool exceptional = strcmp(br->reason, "extinct") != 0
                              && strcmp(br->reason, "stop_row") != 0 && !skipped;
        const bool open = g_sweep_open;   /* the head is out: always finish the line */
        g_sweep_open = false;
        if (open && skipped) {
            printf(" skipped\n");
            fflush(stdout);
            return;
        }
        if (open && !productive && !exceptional && !filled) {
            printf(" died r%u wall=%.1fs\n", br->row, wall);
            fflush(stdout);
            return;
        }
        if (!open && (productive || exceptional)) {
            barren_flush();
            printf("[sweep] %sl%ld", group, li);
        }
        if (open || productive || exceptional) {
            printf(" found=%" PRIu64, g_cfg_found);
            if (g_backtrack_row && g_bt_run.cfg_dup) printf(" repeats=%" PRIu64, g_bt_run.cfg_dup);
            if (g_backtrack_row && g_bt_run.cfg_near_dup)
                printf(" dups=%" PRIu64, g_bt_run.cfg_near_dup);
            if (mincol_cuts()) printf(" below_min_col=%" PRIu64, g_bt_run.cfg_mincol);
            if (score_cuts()) printf(" below_score=%" PRIu64, g_bt_run.cfg_cut_score);
            if (g_unlock_right && g_bt_run.cfg_root_rep)
                printf(" root_repeats=%" PRIu64, g_bt_run.cfg_root_rep);
            if (g_solid) printf(" solid=%d/%" PRIu64, g_solid_cfg_best, g_solid_cfg_pass);
            if (g_solid_dropped) printf(" solid_dropped=%" PRIu64 " (queue cap)", g_solid_dropped);
            printf(" written=%" PRIu64, g_cfg_written);
            if (g_end_dive && g_dive_cfg_best >= 0) printf(" best=%d", g_dive_cfg_best);
            if (g_incomplete_top && g_partial_count) printf(" partials=%zu", g_partial_count);
            if (g_end_dive && g_brk_cfg_best >= 0) printf(" partial_best=%d", g_brk_cfg_best);
            if (g_dive_cfg_undived) printf(" undived=%" PRIu64 " (time)", g_dive_cfg_undived);
            if (exceptional) printf(" stopped=%s at row %u", sweep_reason(br), br->row);
            if (exceptional && g_cfg_capped) printf(" (cap %.0fs)", g_cfg_cap);
            printf(" wall=%.1fs\n", wall);
            fflush(stdout);
            return;
        }

        if (g_cb_n && strcmp(g_cb_group, group)) barren_flush();
        if (!g_cb_n) { snprintf(g_cb_group, sizeof g_cb_group, "%s", group); g_cb_first = li; }
        g_cb_last = li; g_cb_n++; g_cb_wall += wall;
        if (skipped) g_cb_skipped++;
        else if (br->row < (uint32_t)(EDGE_LEN + 2)) g_cb_died[br->row]++;
        return;
    }

    if (g_emit_count + g_partial_count == 0) {          /* nothing to report */
        if (g_sw_armed && !strcmp(g_sw_group, group) && !strcmp(g_sw_key, key)) {
            if (g_sw_n == 0) g_sw_first = li;
            g_sw_last = li; g_sw_n++; g_sw_wall += wall;
            if (g_sw_wall >= SWEEP_QUIET_SEC) sweep_flush();
            return;
        }
        sweep_flush();
        printf("[sweep] %sl%ld %s wall=%.1fs\n", group, li, key, wall);
        fflush(stdout);
        snprintf(g_sw_group, sizeof g_sw_group, "%s", group);
        snprintf(g_sw_key,   sizeof g_sw_key,   "%s", key);
        g_sw_armed = true; g_sw_first = g_sw_last = -1; g_sw_n = 0; g_sw_wall = 0.0;
        return;
    }

    sweep_flush();
    printf("[sweep] %sl%ld %s emitted=%zu", group, li, key, g_emit_count);
    if (g_incomplete_top) printf(" partials=%zu part_total=%zu", g_partial_count, g_partial_total);
    if (g_dive_cfg_undived) printf(" undived=%" PRIu64 " (time)", g_dive_cfg_undived);
    if (g_solid) printf(" solid=%d/%" PRIu64, g_solid_cfg_best, g_solid_cfg_pass);
    if (g_solid_dropped) printf(" solid_dropped=%" PRIu64 " (queue cap)", g_solid_dropped);
    if (g_cfg_capped) printf(" (cap %.0fs)", g_cfg_cap);
    if (dive_form()) printf(" written=%" PRIu64 " wall=%.1fs\n", dv_written() - g_brk_written, wall);
    else            printf(" sol_total=%" PRIu64 " wall=%.1fs\n", g_solution_idx, wall);
    fflush(stdout);
}

/* Data lines in a rotations CSV, counted with the same blank/comment convention
   read_one_border_row uses, but in one pass and without validating any field.
   Only called for --num_rows 0, so an ordinary run with an explicit count opens
   the CSV exactly as before. */
static uint32_t count_border_rows(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) fatal("cannot open rotation CSV %s: %s", path, strerror(errno));
    char *line = NULL; size_t sz = 0; uint32_t n = 0; ssize_t len;
    while ((len = getline(&line, &sz, f)) >= 0) {
        bool nonempty = false;
        for (ssize_t i = 0; i < len; i++) {
            char ch = line[i];
            if (ch == '#' || ch == '%') break;
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') { nonempty = true; break; }
        }
        if (nonempty) n++;
    }
    free(line); fclose(f);
    return n;
}

/* One --exhaust_check entry: ROW:TOL (residual), or ROW:fK (faces left) when f. */
static void exin_ck_add(int row, int tol, bool f) {
    if (row < 1 || g_exin_ck_n >= EXIN_CK_MAX) return;
    g_exin_ck_row[g_exin_ck_n] = row; g_exin_ck_f[g_exin_ck_n] = f; g_exin_ck_tol[g_exin_ck_n++] = tol;
}
/* --blackwood's default checks: one ramp of marked faces left (c14 + c22,
   98 faces in all, edges included) by row, Blackwood's own quantity without
   his frame colour (which --exhaust_border_color fixes low on the board).
   Every row from 2 to S-1 gets ROW:fK and the stop row the same count as its
   tolerance. His floors cut every board by row 6 here (the beam and the
   row-wise search fill whole rows, he checks after every piece); this ramp
   cuts at most about 90% of the boards reaching any row (measured, PROJECT_E555.md
   5.9). With --clue_corners the row-13 clues keep two faces of c22 above a stop
   row below 13 (checked at startup): every row of the ramp allows them. */
static const int g_bw_ck[PUZZLE_SIDE + 1] = { [2] = 66, [3] = 49, [4] = 36, [5] = 26, [6] = 18,
                                              [7] = 14, [8] = 13, [9] = 11, [10] = 9, [11] = 7,
                                              [12] = 5, [13] = 4, [14] = 3, [15] = 3, [16] = 3 };
static void bw_default_checks(void) {
    const int S = (int)g_stop_row;
    /* --backtrack_unlock_right searches the rows above the backtrack row over a
       narrower block and keeps band edges above S: the ramp holds on the beam
       rows only there, and the stop row keeps Blackwood's 3 (122 - 119). */
    const int top = g_unlock_right && (int)g_backtrack_row < S ? (int)g_backtrack_row + 1 : S;
    const int clue = (g_clue_mask & CLUE_CORNERS) && S < 13 ? 2 : 0;   /* row 13's c22 faces stay */
    for (int r = 2; r < top && r < PUZZLE_SIDE; r++) exin_ck_add(r, g_bw_ck[r] + clue, true);
    int k = g_unlock_right ? 3 : g_bw_ck[S <= PUZZLE_SIDE ? S : PUZZLE_SIDE] - 2;   /* the stop row: 2 tighter */
    if (k < 3) k = 3;
    k += clue;
    exin_ck_add(S, k < EXIN_TOLS_MAX ? k : EXIN_TOLS_MAX, false);
}

int main(int argc, char *argv[]) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        if (!strcmp(argv[i], "--random_edges")) g_random_edges = true;
    }
    /* Positional arguments: seed.txt always; rotation.csv only without
       --random_edges (it may still be given, but is ignored in random mode). */
    if (argc < 2 || argv[1][0] == '-') { usage(argv[0]); return 1; }
    const char *seed_path = argv[1], *csv_path = NULL;
    int opt_start = 2;
    if (argc > 2 && argv[2][0] != '-') { csv_path = argv[2]; opt_start = 3; }
    if (!g_random_edges && !csv_path) {
        fprintf(stderr, "rotation.csv is required unless --random_edges is given\n\n");
        usage(argv[0]); return 1;
    }
    bool resume = false;

    for (int i = opt_start; i < argc; i++) {
        if      (!strcmp(argv[i], "--random_edges"))              { /* handled above */ }
        else if (!strcmp(argv[i], "--BL")          && i+1 < argc) g_fixed_corner_pid[0] = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--BR")          && i+1 < argc) g_fixed_corner_pid[1] = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--TL")          && i+1 < argc) g_fixed_corner_pid[2] = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--TR")          && i+1 < argc) g_fixed_corner_pid[3] = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--incomplete_top"))            g_incomplete_top = true;
        else if (!strcmp(argv[i], "--out_dir")     && i+1 < argc) g_out_dir = argv[++i];
        else if (!strcmp(argv[i], "--start_row")   && i+1 < argc) g_start_row = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--num_rows")    && i+1 < argc) g_num_rows = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--samples")     && i+1 < argc) g_samples = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--db_file")     && i+1 < argc) g_db_file = argv[++i];
        else if (!strcmp(argv[i], "--free_edges"))                g_free_edges = true;
        else if (!strcmp(argv[i], "--beam_width")  && i+1 < argc) g_beam_width = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stop_row")    && i+1 < argc) { g_stop_row = (uint32_t)atoi(argv[++i]); g_stop_row_set = true; }
        else if (!strcmp(argv[i], "--blackwood"))               g_blackwood = true;
        else if (!strcmp(argv[i], "--backtrack_row") && i+1 < argc) {
            int v = atoi(argv[++i]);
            g_backtrack_row = v > 0 ? (uint32_t)v : 0;
            g_backtrack_row_set = v > 0;     /* 0: off, the default not applied */
            g_backtrack_off = v <= 0;
        }
        else if (!strcmp(argv[i], "--backtrack_row_factor") && i+1 < argc) {
            char *end; long v = strtol(argv[++i], &end, 10);
            if (*end || v < 0 || v > 1000000L)
                fatal("--backtrack_row_factor needs an integer in 0..1000000, got '%s'", argv[i]);
            g_bt_factor = (uint32_t)v; g_bt_factor_set = true;
        }
        else if (!strcmp(argv[i], "--extend_nodes") && i+1 < argc) {
            char *end; long long v = strtoll(argv[++i], &end, 10);
            if (*end || v > 1000000000LL)
                fatal("--extend_nodes expects an integer up to 1000000000 (< 0: no limit), got '%s'", argv[i]);
            g_extend_nodes = v < 0 ? EXT_NODES_INF : (uint32_t)v; g_extend_set = true;
        }
        else if (!strcmp(argv[i], "--backtrack_min_col") && i+1 < argc) {
            char *end; long v = strtol(argv[++i], &end, 10);
            if (*end || v < 0 || v > EDGE_LEN)
                fatal("--backtrack_min_col expects an integer in 0..%d, got '%s'", EDGE_LEN, argv[i]);
            g_bt_min_col = (uint32_t)v; g_min_col_set = true;
        }
        else if (!strcmp(argv[i], "--backtrack_unlock_right") && i+1 < argc) {
            char *end; long v = strtol(argv[++i], &end, 10), u = -1;
            if (*end == ',') {
                char *e2; u = strtol(end + 1, &e2, 10);
                if (e2 == end + 1 || *e2 || u < 0 || u > PUZZLE_SIDE - 1) u = -2;
                end = e2;
            }
            if (end == argv[i] || *end || u == -2 || v < 0 || v == 1 || v > EDGE_LEN - 1)
                fatal("--backtrack_unlock_right expects H or H,R: H = 0 (off) or 2..%d right "
                      "columns, R = 0..15 the first row that gives them back; got '%s'",
                      EDGE_LEN - 1, argv[i]);
            g_unlock_right = (uint32_t)v;
            g_unlock_row_set = u >= 0;
            if (u >= 0) g_unlock_row = (uint32_t)u;
        }
        else if (!strcmp(argv[i], "--free_top_clue"))             g_free_top_clue = true;
        else if (!strcmp(argv[i], "--no_top_dedup"))              g_top_dedup = false;
        else if (!strcmp(argv[i], "--sideburns") && i+1 < argc) {
            char *end; long k = strtol(argv[++i], &end, 10), f = -2;
            if (end != argv[i] && *end == ',') {
                char *e2; f = strtol(end + 1, &e2, 10);
                if (e2 == end + 1 || f < -1) f = -3;
                end = e2;
            }
            if (end == argv[i] || *end || k < 2 || k > 7 || f == -3)
                fatal("--sideburns expects K[,F]: K in 2..7 band columns per side, F >= -1 the "
                      "last lower row re-tiled (default the backtrack row), got '%s'", argv[i]);
            g_sb_K = (int)k; g_sb_F = (int)f;
        }
        else if (!strcmp(argv[i], "--sideburns_top") && i+1 < argc) {
            char *end; long v = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end || v < 1 || v > PUZZLE_SIDE - 1)
                fatal("--sideburns_top expects T, the bands' last filled row (above --stop_row, "
                      "at most 15), got '%s'", argv[i]);
            g_sb_T = (int)v; g_sb_T_set = true;
        }
        else if (!strcmp(argv[i], "--center_block") && i+1 < argc) {
            char *end; long c = strtol(argv[++i], &end, 10), r = g_cb_R;
            if (end != argv[i] && *end == ',') {
                char *e2; r = strtol(end + 1, &e2, 10);
                if (e2 == end + 1 || r < 1 || r > PUZZLE_SIDE - 2) r = -1;
                end = e2;
            }
            if (end == argv[i] || *end || c < 2 || c > PUZZLE_SIDE - 2 || r < 0)
                fatal("--center_block expects C[,R]: C in 2..14 centre columns, R in 1..14 the "
                      "row a partial's block must complete (default 13), got '%s'", argv[i]);
            g_cb_C = (int)c; g_cb_R = (int)r;
        }
        else if (!strcmp(argv[i], "--emit_hinges") && i+1 < argc) {
            char *end; long v = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end || v < 1 || v > 1000000000L)
                fatal("--emit_hinges expects the configurations per block, 1 or more, got '%s'", argv[i]);
            g_hinges = (uint32_t)v;
        }
        else if (!strcmp(argv[i], "--exhaust_border_color"))      g_exhaust = true;
        else if (!strcmp(argv[i], "--exhaust_inner_color") && i+1 < argc) {
            const char *v = argv[++i];
            if (!strcmp(v, "auto1") || !strcmp(v, "auto2")) {
                g_exin_auto = true;
                g_exhaust_inner = (uint32_t)(v[4] - '0');
            } else {
                char *end; long n = strtol(v, &end, 10);
                if (end == v || *end || n < 0 || n > 8)
                    fatal("--exhaust_inner_color expects an integer in 0..8, auto1 or auto2, got '%s'", v);
                g_exin_auto = false;
                g_exhaust_inner = (uint32_t)n;
            }
        }
        else if (!strcmp(argv[i], "--lambda_exhaust_inner") && i+1 < argc) {
            char *end; g_lambda_exin = strtod(argv[++i], &end);
            if (*end || !(g_lambda_exin >= 0.0 && g_lambda_exin <= 1e6))
                fatal("--lambda_exhaust_inner expects a number in [0,1e6], got '%s'", argv[i]);
        }
        else if (!strcmp(argv[i], "--exhaust_check") && i+1 < argc) {
            const char *q = argv[++i];
            g_exin_ck_n = 0;
            if (!strcmp(q, "none")) q += 4;      /* no check at all */
            while (*q) {
                char *end; long r = strtol(q, &end, 10);
                if (end == q || *end != ':') fatal("--exhaust_check expects ROW:TOL or ROW:fK[,...] or none, got '%s'", argv[i]);
                q = end + 1;
                const bool f = *q == 'f';
                if (f) q++;
                long t = strtol(q, &end, 10);
                if (end == q || t < 0 || g_exin_ck_n >= EXIN_CK_MAX || (*end && *end != ','))
                    fatal("--exhaust_check expects up to %d ROW:TOL or ROW:fK pairs, TOL, K >= 0, got '%s'", EXIN_CK_MAX, argv[i]);
                g_exin_ck_row[g_exin_ck_n] = (int)r; g_exin_ck_f[g_exin_ck_n] = f; g_exin_ck_tol[g_exin_ck_n++] = (int)t;
                q = *end ? end + 1 : end;
            }
        }
        else if (!strcmp(argv[i], "--cap_top")) {
            /* Bare or nonzero = on, 0 = off; the value is taken only when the
               next token is an integer in its entirety. */
            g_cap_top = true; g_cap_top_set = true;
            if (i + 1 < argc) {
                char *end = NULL;
                long v = strtol(argv[i + 1], &end, 10);
                if (end != argv[i + 1] && *end == '\0') { g_cap_top = v != 0; i++; }
            }
        }
        else if (!strcmp(argv[i], "--prefix")) {
            /* The name is optional: bare, the run draws a 6-character code. */
            if (i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) {
                const char *v = argv[++i];
                size_t n = strlen(v);
                if (n == 0 || n > 32) fatal("--prefix must be 1..32 characters, got '%s'", v);
                for (size_t k = 0; k < n; k++)
                    if (!isalnum((unsigned char)v[k]) && v[k] != '_' && v[k] != '.' && v[k] != '-')
                        fatal("--prefix may hold only letters, digits, '_', '.' and '-' "
                              "(no spaces or commas: it starts a CSV cell), got '%s'", v);
                snprintf(g_prefix, sizeof g_prefix, "%s", v);
            } else {
                run_code(g_prefix);
            }
        }
        else if (!strcmp(argv[i], "--end_dive")) {
            /* The value is optional, as for --lambda_corners: a bare --end_dive
               means DV_M_DEFAULT dives per board. */
            long v = DV_M_DEFAULT;
            g_end_dive_bare = true;
            if (i + 1 < argc) {
                char *end = NULL;
                long w = strtol(argv[i + 1], &end, 10);
                if (end != argv[i + 1] && *end == '\0') { v = w; i++; g_end_dive_bare = false; }
            }
            if (v < 10 || v > 1000000000L) fatal("--end_dive must be in 10..1000000000");
            g_end_dive = (uint32_t)v; g_end_dive_set = true;
        }
        else if (!strcmp(argv[i], "--solid")) {
            /* Optional value, as for --end_dive: a bare --solid means SL_M_DEFAULT. */
            long v = SL_M_DEFAULT;
            if (i + 1 < argc) {
                char *end = NULL;
                long w = strtol(argv[i + 1], &end, 10);
                if (end != argv[i + 1] && *end == '\0') { v = w; i++; }
            }
            if (v < 10 || v > 1000000000L) fatal("--solid must be in 10..1000000000");
            g_solid = (uint32_t)v;
        }
        else if (!strcmp(argv[i], "--keep_fillable")) {
            /* Optional value: the next token is one when it starts like a number. */
            const char *v = i + 1 < argc ? argv[i + 1] : "";
            g_mt_set = true; g_mt_B = MT_B_DEFAULT; g_mt_T = MT_T_DEFAULT;
            if (isdigit((unsigned char)v[v[0] == '-'])) {
                char junk;
                g_mt_T = 100; i++;
                const int k = sscanf(v, "%d,%d%c", &g_mt_B, &g_mt_T, &junk);
                if ((k != 1 && k != 2) || (k == 1 && v[strspn(v, "0123456789")]) || g_mt_B < 1 || g_mt_B > 100
                    || g_mt_T < 1 || g_mt_T > 100)
                    fatal("--keep_fillable expects B[,T], the percentages kept, each in 1..100 (bare: 50,30)");
            }
        }
        else if (!strcmp(argv[i], "--solid_wall_holes") && i+1 < argc) {
            g_solid_wall = atoi(argv[++i]); g_solid_wall_set = true;
            if (g_solid_wall < 0 || g_solid_wall > NUM_PIECES) fatal("--solid_wall_holes must be in 0..256");
        }
        else if (!strcmp(argv[i], "--solid_min") && i+1 < argc) {
            g_solid_min = atoi(argv[++i]); g_solid_min_set = true;
            if (g_solid_min < 0 || g_solid_min > NUM_PIECES) fatal("--solid_min must be in 0..256");
        }
        else if (!strcmp(argv[i], "--corner_seeds") && i+1 < argc) {
            g_corner_seeds = atoi(argv[++i]);
            if (g_corner_seeds < 0 || g_corner_seeds > 64) fatal("--corner_seeds must be in 0..64");
        }
        else if (!strcmp(argv[i], "--end_polish") && i+1 < argc) {
            g_end_polish = atoi(argv[++i]); g_end_polish_set = true;
            if (g_end_polish < 0) fatal("--end_polish must be >= 0");
        }
        else if (!strcmp(argv[i], "--emit_score") && i+1 < argc) {
            g_emit_score = atoi(argv[++i]); g_emit_score_set = true;
        }
        else if (!strcmp(argv[i], "--beam_expand") && i+1 < argc) g_beam_expand = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--beam_expand_row") && i+1 < argc) g_beam_expand_row = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lambda_Mahalanobis") && i+1 < argc) g_lambda_maha = atof(argv[++i]);
        else if (!strcmp(argv[i], "--lambda_J")    && i+1 < argc) g_lambda_J = atof(argv[++i]);
        else if (!strcmp(argv[i], "--root_with_Maha")) g_root_maha = true;
        else if (!strcmp(argv[i], "--lambda_corners")) {
            /* The value is optional: taken only when the next token is a number
               in its entirety, so `--lambda_corners --stop_row 12` is the bare
               flag followed by another flag, not a parse error. */
            g_lambda_corners = TC_LAMBDA_DEFAULT;
            if (i + 1 < argc) {
                char *end = NULL;
                double v = strtod(argv[i + 1], &end);
                if (end != argv[i + 1] && *end == '\0') { g_lambda_corners = v; i++; }
            }
        }
        else if (!strcmp(argv[i], "--clue_center"))               g_clue_mask |= CLUE_CENTER;
        else if (!strcmp(argv[i], "--no_clue_center"))            g_no_clue_center = true;
        else if (!strcmp(argv[i], "--clue_corners"))              g_clue_mask |= CLUE_CORNERS;
        else if (!strcmp(argv[i], "--lambda_reserve") && i+1 < argc) g_lambda_reserve = atof(argv[++i]);
        else if (!strcmp(argv[i], "--pin_clue")    && i+1 < argc) g_pin_clue = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bc_window")   && i+1 < argc) {
            unsigned nb = 0, nc = 0;
            /* Bounded above as well: b_left is B_TRY + nB - 1 as an int, so an
               absurd nB would overflow it negative and the B loop would never
               run -- an empty beam instead of a slow one. */
            if (sscanf(argv[++i], "%u,%u", &nb, &nc) != 2
                || nb < 1 || nc < 1 || nb > BC_WINDOW_MAX || nc > BC_WINDOW_MAX)
                fatal("--bc_window needs nB,nC in 1..%d (e.g. 3,2)", BC_WINDOW_MAX);
            g_bc_nB = nb; g_bc_nC = nc;
        }
        else if (!strcmp(argv[i], "--bc_window_accept") && i+1 < argc) {
            char *end; g_bc_accept = strtod(argv[++i], &end);
            if (*end || !(g_bc_accept >= 0.0 && g_bc_accept <= 1.0))
                fatal("--bc_window_accept needs F in [0,1]");
        }
        else if (!strcmp(argv[i], "--frac_rand")   && i+1 < argc) g_frac_rand = atof(argv[++i]);
        else if (!strcmp(argv[i], "--parent_cap")  && i+1 < argc) { g_parent_cap = (uint32_t)atoi(argv[++i]); g_parent_cap_set = true; }
        else if (!strcmp(argv[i], "--pool_factor") && i+1 < argc) g_pool_factor = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--top_bottoms") && i+1 < argc) g_top_bottoms = atol(argv[++i]);
        else if (!strcmp(argv[i], "--top_columns") && i+1 < argc) g_top_columns = atol(argv[++i]);
        else if (!strcmp(argv[i], "--tau_bottoms") && i+1 < argc) g_tau_bottoms = atof(argv[++i]);
        else if (!strcmp(argv[i], "--tau_columns") && i+1 < argc) g_tau_columns = atof(argv[++i]);
        else if (!strcmp(argv[i], "--bail_columns") && i+1 < argc) g_bail_columns = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--print_cmd"))       { /* accepted, nothing to do: [cmd] always prints */ }
        else if (!strcmp(argv[i], "--threads")     && i+1 < argc) g_nthreads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rng_seed")    && i+1 < argc) { unsigned long long s; if (!parse_u64_token(argv[++i], &s)) fatal("--rng_seed needs an integer"); g_master_seed = (uint64_t)s; g_seed_given = true; }
        else if (!strcmp(argv[i], "--time_limit")  && i+1 < argc) {
            const char *v = argv[++i];
            if (!strncmp(v, "auto", 4) && (!v[4] || v[4] == ',')) {
                g_time_auto = true;
                if (v[4]) {
                    char *end;
                    g_time_K = strtod(v + 5, &end);
                    if (end == v + 5 || *end || !(g_time_K >= 1.0))
                        fatal("--time_limit auto,K expects K >= 1, got '%s'", v);
                }
            } else {
                g_time_auto = false;
                g_config_time_sec = parse_secs(argv[i - 1], v);
            }
        }
        else if (!strcmp(argv[i], "--wall_time")       && i+1 < argc) { g_max_wall_sec = parse_secs(argv[i], argv[i + 1]); i++; }
        else if (!strcmp(argv[i], "--max_emitted")     && i+1 < argc) g_max_partials = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--max_partials")    && i+1 < argc) {
            char *end; long long v = strtoll(argv[++i], &end, 10);
            if (end == argv[i] || *end || v < 0)
                fatal("--max_partials expects a whole number, 0 (off) or more, got '%s'", argv[i]);
            g_partial_cap = (uint64_t)v; g_partial_cap_set = true;
        }
        else if (!strcmp(argv[i], "--resume"))          resume = true;
        else if (!strcmp(argv[i], "--verbose"))         g_verbose = true;
        else { fprintf(stderr, "Unknown argument: %s\n\n", argv[i]); usage(argv[0]); return 1; }
    }
    /* --time_limit auto starts generous: today's 600 s, or a tenth of the run. */
    if (g_max_wall_sec / 10.0 > g_time_start) g_time_start = g_max_wall_sec / 10.0;
    /* Measured default (5.13): the backtracker from row DEF_BT_ROW when the
       stop row is above it. The rest of the defaults follow the presets. */
    if (!g_backtrack_row_set && !g_backtrack_off && g_stop_row > DEF_BT_ROW) {
        g_backtrack_row = DEF_BT_ROW;
        g_backtrack_row_set = true;
    }
    if (g_blackwood) {                   /* the preset: explicit flags win */
        if (!g_random_edges) fatal("--blackwood samples its borders: it needs --random_edges");
        if (g_exin_auto) fatal("--blackwood fixes its marks (c%d, c%d): not with --exhaust_inner_color auto%u",
                               BW_C1, BW_C2, g_exhaust_inner);
        if (g_exhaust_inner && g_exhaust_inner != 2)
            fatal("--blackwood marks two colours (c%d, c%d): not with --exhaust_inner_color %u",
                  BW_C1, BW_C2, g_exhaust_inner);
        g_exhaust_inner = 2;
        g_exhaust = true;
        if (!g_stop_row_set) g_stop_row = 10;
        if (!g_parent_cap_set) g_parent_cap = 16;   /* the few boards that pass the checks may fill more of the beam */
        if (!g_unlock_right) {           /* unlock: its own min_col default; the halo fill dives */
            if (!g_min_col_set && g_backtrack_row_set && !g_sb_K && !g_cb_C) { g_bt_min_col = 3; g_min_col_set = true; }
            if (!g_end_dive_set) g_end_dive = 5000;
            if (!g_end_polish_set) g_end_polish = 6000;
        }
        g_top_dedup = false;             /* near-twin tops can extend differently */
    }
    /* Measured defaults, where the flags are not given: the centre clue, the
       backtracker's roots factor, and with the column extension its min_col. */
    if (g_no_clue_center) {
        if ((g_clue_mask & CLUE_CENTER) || g_pin_clue)
            fatal("--no_clue_center with --clue_center or --pin_clue: drop one of the two");
    } else g_clue_mask |= CLUE_CENTER;
    if (g_backtrack_row_set && !g_bt_factor_set) g_bt_factor = DEF_BT_FACTOR;
    if (g_backtrack_row_set && !g_min_col_set && !g_sb_K && !g_cb_C && !g_unlock_right
        && g_extend_nodes)
        g_bt_min_col = DEF_MIN_COL;

    if (g_nthreads <= 0) g_nthreads = omp_get_max_threads();
    /* An explicit --rng_seed 0 is a SUPPLIED seed, not an absent one. Keying the
       clock fallback off the value meant `--rng_seed 0` set g_seed_given and then
       got a clock/PID seed anyway -- which passes the --resume guard below
       while the border ranking it indexes is different on every run. */
    if (!g_seed_given) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        g_master_seed = splitmix64(((uint64_t)ts.tv_sec << 20) ^ (uint64_t)ts.tv_nsec
                                   ^ ((uint64_t)getpid() << 44));
        if (g_master_seed == 0) g_master_seed = 1;
    }
    if (!(g_lambda_corners >= 0.0 && g_lambda_corners <= 1e6))
        fatal("--lambda_corners must be in [0,1e6] (0 = off)");
    if (!(g_lambda_reserve >= 0.0 && g_lambda_reserve <= 1e6))
        fatal("--lambda_reserve must be in [0,1e6]");
    if (g_lambda_reserve > 0.0 && g_random_edges)
        fatal("--lambda_reserve reads Stage A's reserve marks from a rotations row; "
              "--random_edges has none");
    g_corners_on = (g_lambda_corners > 0.0);
    g_aux_on = g_corners_on || g_lambda_reserve > 0.0;
    if (g_corners_on) {
        if (g_random_edges)
            fatal("--lambda_corners needs a rotations file, not --random_edges: the "
                  "catalog is built from the sides it deals");
        /* --free_edges: any unused edge may end a row, so the top border and the
           right column above the stop row are one pool. The catalog then lets
           each edge dealt to the top or to the right fill a TR block side cell
           or witness the top border (E555_database.c). */
        g_tc_pool_top_right = g_free_edges;
        if (g_stop_row > (uint32_t)(PUZZLE_SIDE - 4))
            fatal("--lambda_corners needs --stop_row 12 or below: rows 13-14 hold the "
                  "corner blocks it protects");
    }
    if (g_beam_width == 0) fatal("--beam_width must be positive");
    if (g_beam_width > (1u << 24)) fatal("--beam_width above 2^24 not supported");
    if (g_beam_expand < 1 || g_beam_expand > 64) fatal("--beam_expand must be in 1..64");
    if (g_beam_expand_row < 2) fatal("--beam_expand_row must be >= 2");
    if (g_stop_row == 0 || g_stop_row > (uint32_t)MAX_DRILL_DEPTH)
        fatal("--stop_row must be in 1..%d (rows 14-15 belong to Stage C)", MAX_DRILL_DEPTH);
    if (g_sb_T_set && !g_sb_K)
        fatal("--sideburns_top sets the top row of the --sideburns bands: add --sideburns K");
    if (g_sb_K) {
        if (!g_backtrack_row_set)
            fatal("--sideburns completes the backtracker's stop-row boards: add --backtrack_row N");
        if (g_min_col_set)
            fatal("--sideburns %d sets its own columns (0..%d and %d..15): drop --backtrack_min_col",
                  g_sb_K, g_sb_K - 1, PUZZLE_SIDE - g_sb_K);
        if (g_cap_top_set && g_cap_top)
            fatal("--cap_top closes the top over the column-major extension, which --sideburns "
                  "replaces: drop it");
        if (g_free_top_clue)
            fatal("--free_top_clue acts in the column-major extension, which --sideburns "
                  "replaces: drop one of the two");
        if (g_unlock_right)
            fatal("--backtrack_unlock_right and --sideburns are two different extensions: "
                  "drop one of the two");
        if (g_lambda_corners > 0.0)
            fatal("--lambda_corners protects top-corner blocks built on the configuration's "
                  "frame, which --sideburns re-deals: drop one of the two");
        if (g_cb_C)
            fatal("--sideburns and --center_block are two different extensions: drop one of the two");
        /* --incomplete_top: the tickets still go to row 15, and the bands of a
           board without one are written to the partials from row T. */
        if (g_incomplete_top && !g_sb_T_set) g_sb_T = PUZZLE_SIDE - 2;
        if (g_incomplete_top && g_sb_T == PUZZLE_SIDE - 1)
            fatal("--sideburns_top 15 with --incomplete_top: T is the partials' top row, at most 14");
        if (g_sb_T <= (int)g_stop_row)
            fatal("--sideburns_top %d: the bands' last filled row must be above --stop_row %u",
                  g_sb_T, g_stop_row);
        if (g_sb_F == -2) g_sb_F = (int)g_backtrack_row;
        if (g_sb_F > (int)g_backtrack_row)
            fatal("--sideburns %d,%d: F must be in -1..%u (--backtrack_row): the band rows "
                  "above it are the backtracker's", g_sb_K, g_sb_F, g_backtrack_row);
        if (!g_extend_set) g_extend_nodes = SB_DEFAULT_NODES;
        if (!g_extend_nodes)
            fatal("--sideburns needs a node budget per board: --extend_nodes 0 turns it off");
    }
    if (g_cb_C) {
        if (!g_backtrack_row_set)
            fatal("--center_block completes the backtracker's stop-row boards: add --backtrack_row N");
        if (g_min_col_set)
            fatal("--center_block replaces the column-major extension: drop --backtrack_min_col");
        if (g_cap_top_set && g_cap_top)
            fatal("--cap_top closes the top over the column-major extension, which --center_block "
                  "replaces: drop it");
        if (g_free_top_clue)
            fatal("--free_top_clue acts in the column-major extension, which --center_block "
                  "replaces: drop one of the two");
        if (g_unlock_right)
            fatal("--backtrack_unlock_right and --center_block are two different extensions: "
                  "drop one of the two");
        if (g_incomplete_top && g_cb_R <= (int)g_stop_row)
            fatal("--center_block %d,%d: R, the row a partial's block must complete, must be above "
                  "--stop_row %u", g_cb_C, g_cb_R, g_stop_row);
        g_cb_c0 = PUZZLE_SIDE / 2 - (g_cb_C + 1) / 2;
        g_cb_c1 = PUZZLE_SIDE / 2 - 1 + g_cb_C / 2;
        if (!g_extend_set) g_extend_nodes = SB_DEFAULT_NODES;
        if (!g_extend_nodes)
            fatal("--center_block needs a node budget per board: --extend_nodes 0 turns it off");
        g_top_dedup = false;             /* a near twin is another problem here */
    }
    if (g_unlock_right && !g_backtrack_row_set)
        fatal("--backtrack_unlock_right gives back columns of the rows the backtracker "
              "searches%s: add --backtrack_row N", g_incomplete_top ? " (and so does its "
              "--incomplete_top: a beam grown straight to the top is not unlocked)" : "");
    /* The unlock row: by default the first backtracked row, so no piece the beam
       placed is given back. Above the stop row nothing is given back: off. */
    if (g_unlock_right && !g_unlock_row_set) g_unlock_row = g_backtrack_row + 1;
    if (g_unlock_right && g_unlock_row > g_stop_row) { g_unlock_noop = g_unlock_right; g_unlock_right = 0; }
    if (g_unlock_right) {
        const int W = PUZZLE_SIDE - 1 - (int)g_unlock_right;
        if (g_min_col_set && g_bt_min_col > g_unlock_right)
            fatal("--backtrack_min_col counts the band columns left open under "
                  "--backtrack_unlock_right %u: it must be in 0..%u", g_unlock_right, g_unlock_right);
        if (!g_min_col_set) g_bt_min_col = g_unlock_right;
        if (g_bt_min_col < g_unlock_right && !g_extend_nodes)
            fatal("--backtrack_min_col %u needs %u whole layer(s) of the extension: "
                  "--extend_nodes 0 turns it off", g_bt_min_col, g_unlock_right - g_bt_min_col);
        if (g_corners_on)
            fatal("--lambda_corners protects top-corner blocks built on the configuration's "
                  "frame, which --backtrack_unlock_right leaves open: drop one of the two");
        if (g_free_top_clue)
            fatal("--free_top_clue acts in the column-major extension, which "
                  "--backtrack_unlock_right replaces: drop one of the two");
        if (g_cap_top_set && g_cap_top)
            fatal("--cap_top closes the top border over the column-major extension; under "
                  "--backtrack_unlock_right the layered extension places the frame itself");
        g_cap_top = false;
        if (g_clue_mask & CLUE_CORNERS) {
            if (W < 13 && g_unlock_row <= 2 && g_backtrack_row < 2)
                fatal("--backtrack_unlock_right %u with --clue_corners needs --backtrack_row 2 or "
                      "more: the (2,13) clue goes home in the band, so the beam must place the "
                      "cell beside it", g_unlock_right);
            g_band_pins = true;
        }
        g_last_inner = W;
        g_block_mask = (uint16_t)((1u << (W + 1)) - 1u);
    }
    if (g_backtrack_row_set) {
        if (g_backtrack_row == 0 || g_backtrack_row >= g_stop_row)
            fatal("--backtrack_row must be in 1..%u (below --stop_row %u)",
                  g_stop_row - 1, g_stop_row);
        if (g_bt_min_col && !g_extend_nodes && !g_unlock_right)
            fatal("--backtrack_min_col %u needs the extension: --extend_nodes 0 turns it off",
                  g_bt_min_col);
    }
    if (g_partial_cap && !g_incomplete_top)
        fatal("--max_partials caps the partials of --incomplete_top: add it, or drop --max_partials");
    if (g_incomplete_top && !g_partial_cap_set) g_partial_cap = MAX_EMITTED_DEFAULT;
    if (g_bt_factor_set && !g_backtrack_row_set)
        fatal("--backtrack_row_factor sets how many roots the backtracker gets: "
              "add --backtrack_row N");
    if ((g_extend_set || g_min_col_set) && !g_backtrack_row_set)
        fatal("--extend_nodes and --backtrack_min_col extend the backtracker's stop-row "
              "boards: add --backtrack_row N");
    if (!g_top_dedup && !g_backtrack_row_set)
        fatal("--no_top_dedup turns off a filter of the backtracker's stop-row boards: "
              "add --backtrack_row N");
    if (g_hinges && !g_backtrack_row_set)
        fatal("--emit_hinges counts the rows of the backtracker's search: add --backtrack_row N");
    if (g_free_top_clue) {
        if (!(g_clue_mask & CLUE_CORNERS))
            fatal("--free_top_clue frees the row-13 corner clues: add --clue_corners");
        if (!g_backtrack_row_set || !g_extend_nodes)
            fatal("--free_top_clue acts in the extension above the stop row: it needs "
                  "--backtrack_row N and --extend_nodes > 0");
    }
    g_col_check = g_bt_min_col > 0 && !g_unlock_right;
    for (int r = 0; r <= PUZZLE_SIDE; r++) g_exin_tol[r] = -1;
    if (g_exhaust_inner) {
        if (g_stop_row < 2)
            fatal("--exhaust_inner_color checks row stop_row-1: it needs --stop_row 2 or more");
        if (g_exin_auto) {
            if (gen_stop_row() <= EXIN_AUTO_ROW)
                fatal("--exhaust_inner_color auto%u votes after beam row %d: the beam must run past it "
                      "(--backtrack_row, or --stop_row without it, above %d)", g_exhaust_inner,
                      EXIN_AUTO_ROW, EXIN_AUTO_ROW);
        }
        /* The default checks of each mode. An explicit --exhaust_check replaces
           them all: rows it leaves out, the stop row included, get no check. */
        if (g_exin_ck_n < 0) {
            g_exin_ck_n = 0;
            g_exin_ck_default = true;
            if (g_blackwood) bw_default_checks();
            else if (g_exin_auto) {               /* a soft check in the search: row 8, or S-1 below it */
                const int r = (int)g_stop_row - 1 < EXIN_AUTO_CK_ROW ? (int)g_stop_row - 1 : EXIN_AUTO_CK_ROW;
                if (r > EXIN_AUTO_ROW) exin_ck_add(r, g_exhaust_inner == 1 ? 10 : 14, false);
                exin_ck_add((int)g_stop_row, g_exhaust_inner == 1 ? EXIN_AUTO_TOL1 : EXIN_AUTO_TOL2, false);
            } else {                              /* S-1 loose, S at 4N faces */
                exin_ck_add((int)g_stop_row - 1, 6, false);
                exin_ck_add((int)g_stop_row, (int)(4 * g_exhaust_inner), false);
            }
        }
        for (int k = 0; k < g_exin_ck_n; k++) {
            if (g_exin_ck_row[k] < 1 || g_exin_ck_row[k] > (int)g_stop_row)
                fatal("--exhaust_check row %d is not in 1..stop_row (%u)", g_exin_ck_row[k], g_stop_row);
            if (g_exin_ck_row[k] == (int)g_stop_row && g_exin_ck_tol[k] > EXIN_TOLS_MAX)
                fatal("--exhaust_check %u:%d: at most %d marked faces may stay at the stop row",
                      g_stop_row, g_exin_ck_tol[k], EXIN_TOLS_MAX);
            g_exin_tol[g_exin_ck_row[k]] = g_exin_ck_tol[k];
            g_exin_f[g_exin_ck_row[k]] = g_exin_ck_f[k] && g_exin_ck_row[k] < (int)g_stop_row;
        }
        g_exin_tolS = g_exin_tol[g_stop_row] >= 0 ? g_exin_tol[g_stop_row] : EXIN_TOLS_OFF;
        g_exin_notop_row = (int)g_stop_row;
        g_exin_K = exin_K(g_exhaust_inner);
        g_exin_bias = g_lambda_exin > 0.0;
        g_aux_on = g_aux_on || g_exin_bias;
    }
    /* With dives, the default bar is 450; without them it only matters given
       (under --backtrack_unlock_right), so 0 never cuts by default. */
    if (!g_emit_score_set) g_emit_score = g_end_dive ? DEF_EMIT_DIVE : 0;
    if (g_emit_score < 0 || g_emit_score > 480) fatal("--emit_score must be in 0..480");
    if (g_solid_min_set && !g_solid) fatal("--solid_min is the floor of --solid: add --solid");
    if (g_solid_wall_set && (!g_solid || !g_sb_K))
        fatal("--solid_wall_holes cuts --sideburns tickets before --solid: add --sideburns K and --solid");
    if (g_mt_set) {
        if (!g_backtrack_row) fatal("--keep_fillable ranks the backtracker's stop-row boards: add --backtrack_row N");
        if (g_unlock_right)
            fatal("--keep_fillable compares whole stop rows, which --backtrack_unlock_right does not fill: drop one of the two");
        if (g_incomplete_top) fatal("--keep_fillable does not rank the partials of --incomplete_top: drop one of the two");
        if (g_sb_T < PUZZLE_SIDE - 1) fatal("--keep_fillable compares bands filled to row 15: drop --sideburns_top");
        if (g_hinges) fatal("--emit_hinges counts every row the search accepts: not with --keep_fillable");
        if (g_mt_T < 100 && !g_solid)
            fatal("--keep_fillable's second number (bare: 30) picks the tickets --solid searches: add --solid, or give the first alone");
    }
    if (g_solid) {
        if (g_end_dive_bare) g_end_dive = SL_DIVE_DEFAULT;
        if (g_end_dive && !g_end_polish_set) g_end_polish = SL_POLISH_DEFAULT;
        if (g_end_dive && !g_solid_min_set) g_solid_min = SL_MIN_DIVE_DEFAULT;
        if (g_hinges) fatal("--emit_hinges writes raw rows: not with --solid");
    }
    if (g_end_polish >= 0 && !g_end_dive)
        fprintf(stderr, "[warn] --end_polish has no effect without --end_dive\n");
    if (g_emit_score_set && !g_end_dive && !g_unlock_right)
        fprintf(stderr, "[warn] --emit_score has no effect without --end_dive\n");
    if (!(fabs(g_lambda_maha) <= 1e6)) fatal("--lambda_Mahalanobis in [-1e6,1e6]");
    if (!(fabs(g_lambda_J) <= 1e6))    fatal("--lambda_J in [-1e6,1e6]");
    /* No clue cap on --stop_row. Row 13's two clues are reserved, never pinned,
       and the attach in board_arrays yields to a searched row 13 -- which is
       built from other pieces, so the clues are left off rather than written on
       top of them. */
    if (!(g_tau_bottoms >= 0.0 && g_tau_bottoms <= 1e6)) fatal("--tau_bottoms in [0,1e6]");
    if (!(g_tau_columns >= 0.0 && g_tau_columns <= 1e6)) fatal("--tau_columns in [0,1e6]");
    if (g_frac_rand < 0.0 || g_frac_rand > 1.0) fatal("--frac_rand must be in [0,1]");
    if (g_pool_factor == 0) g_pool_factor = 1;
    bool any_fixed_corner = false;
    for (int r = 0; r < 4; r++) {
        if (g_fixed_corner_pid[r] < 0) continue;
        any_fixed_corner = true;
        if (g_fixed_corner_pid[r] >= (int)NUM_PIECES)
            fatal("--BL/--BR/--TL/--TR piece index must be in 0..%d", NUM_PIECES - 1);
    }
    if (any_fixed_corner && !g_random_edges)
        fatal("--BL/--BR/--TL/--TR are only valid with --random_edges");
    if (g_exhaust && !g_random_edges)
        fatal("--exhaust_border_color needs --random_edges (a rotations file fixes the frame)");
    g_exhaust_rows = (int)g_stop_row;
    if (g_random_edges) {
        g_free_edges = true;               /* the border is not a fixed assignment */
        if (resume) fatal("--resume is not supported with --random_edges (borders are sampled fresh)");
    }
    /* The checkpoint stores (border_row, bottom index, column index) into the
       RANKED arrays. At tau > 0 that ranking is a Gumbel permutation drawn from
       the master seed, which defaults to a clock/PID mixture -- so resuming
       without pinning the seed would silently land on a different permutation,
       re-running some configs and skipping others. */
    if (resume && (g_tau_bottoms > 0.0 || g_tau_columns > 0.0) && !g_seed_given)
        fatal("--resume with --tau_bottoms/--tau_columns needs the "
              "original --rng_seed (the checkpoint indexes a seed-dependent ordering)");

    /* --num_rows 0 means "the rest of the file" (fixed/rotation mode only; under
       --random_edges there is no file to exhaust, and --samples governs that
       mode's count instead). Resolved before the banner so [cfg] and [cmd]
       report the count the run will really use. */
    /* The rotations file is checked here, before anything slow: with an
       explicit --num_rows it used to be opened only after the chain database
       was built or loaded, so a missing file surfaced minutes into the run. */
    if (!g_random_edges) {
        uint32_t rot_lines = count_border_rows(csv_path);       /* fatal if unreadable */
        if (rot_lines == 0) fatal("rotation CSV %s holds no border row", csv_path);
        if (g_start_row >= rot_lines)
            fatal("--start_row %u is past the last border row of %s (%u rows)",
                  g_start_row, csv_path, rot_lines);
        if (g_num_rows == 0) g_num_rows = rot_lines - g_start_row;
    }

    /* --pin_clue: narrow the search to ONE of the four clue frames.
     *
     * g_clue_orients has always been read by the search -- the reserve loop in
     * beam_init_border, init_clue_tables, clue_dump_schedule, expand_clue_row,
     * expand_row and clue_row_pinned all gate on it -- but nothing ever assigned
     * it, so every clued run hedged over all four. Pinning is therefore a
     * SIMPLIFICATION and not a new mechanism: expand_clue_row stops expanding
     * each parent once per enabled orientation, and the beam stops holding
     * boards from four different frames for the dedup hash to keep apart.
     *
     * It turns on the CENTER clue and nothing else. Whether to also demand the
     * corner clues is a separate question with a separate price -- g_db_exclude
     * is gated per clue, so --clue_corners takes four more pieces out of the
     * chain database -- so that stays an explicit flag.
     *
     * Resolved here for the same reason --num_rows is, just above: the banner
     * and the [cmd] line must report the frame the run will really use. */
    if (g_pin_clue) {
        g_clue_mask   |= CLUE_CENTER;
        g_clue_orients = (uint8_t)(1u << clue_orient_for_pin(g_pin_clue));
    }
    if (g_unlock_right && (g_clue_mask & CLUE_CENTER))
        for (int o = 0; o < 4; o++) {
            if (!(g_clue_orients & (1u << o))) continue;
            const ClueCell *cc = &g_clue[o][0];
            if (!unlock_in_block((int)cc->row, (int)cc->col))
                fatal("--backtrack_unlock_right %u leaves the centre clue's cell (%u,%u) outside "
                      "the block rows 0..%u x columns 0..%d: lower H, raise R or --stop_row, or pin "
                      "another frame with --pin_clue", g_unlock_right, cc->row, cc->col,
                      g_stop_row, g_last_inner);
        }

    printf("\n=== E555 beamer ===\n\n");
    print_time_stamp("started", -1.0);
    print_cmd(argv[0], seed_path, csv_path, resume);
    printf("[cfg] seed_file=%s rotations_file=%s out_dir=%s\n",
           seed_path, csv_path ? csv_path : "(none: --random_edges)", g_out_dir);
    if (g_random_edges)
        printf("[cfg] rng_seed=%" PRIu64 " threads=%d verbose=%d random_edges=%d free_edges=%d samples=%u\n",
               g_master_seed, g_nthreads, g_verbose?1:0, g_random_edges?1:0, g_free_edges?1:0,
               g_samples);
    else
        printf("[cfg] rng_seed=%" PRIu64 " threads=%d verbose=%d random_edges=%d free_edges=%d start_row=%u num_rows=%u\n",
               g_master_seed, g_nthreads, g_verbose?1:0, g_random_edges?1:0, g_free_edges?1:0,
               g_start_row, g_num_rows);
    printf("[cfg] incomplete_top=%d resume=%d corners BL/BR/TL/TR=%d/%d/%d/%d\n",
           g_incomplete_top?1:0, resume?1:0, g_fixed_corner_pid[0], g_fixed_corner_pid[1],
           g_fixed_corner_pid[2], g_fixed_corner_pid[3]);
    printf("[cfg] beam_width=%u stop_row=%u expand=%ux@row%u\n",
           g_beam_width, g_stop_row, g_beam_expand, g_beam_expand_row);
    if (g_backtrack_row && g_bt_factor)
        printf("[cfg] backtrack_row=%u factor=%u (beam through row %u, its best %u x width "
               "boards the roots of an exhaustive row-major search to row %u)\n",
               g_backtrack_row, g_bt_factor, g_backtrack_row, g_bt_factor, g_stop_row);
    else if (g_backtrack_row)
        printf("[cfg] backtrack_row=%u factor=0 (beam through row %u, then an exhaustive "
               "row-major search of every row-%u candidate to row %u)\n",
               g_backtrack_row, g_backtrack_row, g_backtrack_row, g_stop_row);
    if (g_unlock_noop)
        printf("[cfg] backtrack_unlock_right=%u,%u: the unlock row is above stop row %u, so "
               "nothing is given back (off)\n", g_unlock_noop, g_unlock_row, g_stop_row);
    if (g_unlock_right) {
        const int W = g_last_inner, U = (int)g_unlock_row, N = (int)g_backtrack_row;
        printf("[cfg] backtrack_unlock_right=%u,%d (rows %d..%u give back columns %d..15",
               g_unlock_right, U, U, g_stop_row, W + 1);
        if (U <= N) printf(", the roots' rows %d..%d included", U > 0 ? U : 1, N);
        if (U > 0) printf("; rows 0..%d stay whole", U - 1);
        printf("; the board is that block, the rest is the band, frame and corners "
               "included)\n");
        if (g_extend_nodes)
            printf("[cfg] extend_nodes=%lld (each row-%u board grows the band in layers hugging the "
                   "block: up column %d+k from row %d, then left along row %u+k to column 0; any "
                   "edge on any side, up to %lld nodes (-1: no limit); written from its deepest "
                   "prefix%s)\n", ext_nodes_arg(), g_stop_row, W, U, g_stop_row, ext_nodes_arg(),
                   g_incomplete_top ? ", which may hold one break past the layers min_col asks for"
                                    : ", break-free");
        if (mincol_cuts()) {
            /* Layers 1..L cover columns W+1..15-K and rows S+1..S+L, so K = 0 with
               S+H >= 15 asks for the whole board. */
            const int L = (int)(g_unlock_right - g_bt_min_col);
            const int top = (int)g_stop_row + L < PUZZLE_SIDE - 1 ? (int)g_stop_row + L : PUZZLE_SIDE - 1;
            printf("[cfg] backtrack_min_col=%u (band columns left open: only boards whose "
                   "extension completes layers 1..%d, out to column %u and up to row %d%s, are "
                   "written)\n", g_bt_min_col, L, 15 - g_bt_min_col, top,
                   g_bt_min_col == 0 && top == PUZZLE_SIDE - 1 ? ", i.e. the whole board" : "");
        } else
            printf("[cfg] backtrack_min_col=%u (band columns left open: every stop-row board is "
                   "written with its extension)\n", g_bt_min_col);
        if (score_cuts())
            printf("[cfg] emit_score=%d (a board whose extended board matches fewer edges is not "
                   "written)\n", g_emit_score);
    } else if (g_sb_K) {
        printf("[cfg] sideburns=%d,%d (no extension: each row-%u board gets columns 0..%d and %d..15 "
               "filled to row %d%s, their rows 0..%d re-tiled for pieces; boards whose two bands "
               "cannot both be filled are dropped; up to %lld nodes a board (-1: no limit))\n",
               g_sb_K, g_sb_F, g_stop_row, g_sb_K - 1, PUZZLE_SIDE - g_sb_K,
               g_incomplete_top ? PUZZLE_SIDE - 1 : g_sb_T,
               g_incomplete_top ? " (--incomplete_top: a board without such a ticket writes its "
                                  "tickets to row --sideburns_top to the partials)"
               : g_sb_T < PUZZLE_SIDE - 1 ? " (--sideburns_top: the band rows above it left open)" : "",
               g_sb_F, ext_nodes_arg());
    } else if (g_cb_C) {
        printf("[cfg] center_block=%d,%d (no extension: each row-%u board gets columns %d..%d filled "
               "to row 15, row by row; every distinct complete block is written%s; up to %lld nodes "
               "a board (-1: no limit))\n", g_cb_C, g_cb_R, g_stop_row, g_cb_c0, g_cb_c1,
               g_incomplete_top ? "; a board without one goes to the partials at its longest run, "
                                  "if that completes row R" : "", ext_nodes_arg());
    } else {
        if (g_backtrack_row && g_extend_nodes)
            printf("[cfg] extend_nodes=%lld (each row-%u board continues column by column, rows %u..14, "
                   "up to %lld nodes (-1: no limit); written from its deepest zero-break prefix%s)\n",
                   ext_nodes_arg(), g_stop_row, g_stop_row + 1, ext_nodes_arg(),
                   bt_breaks() ? "; then, past column --backtrack_min_col, searched again with one "
                                 "break, for one-break stop rows and, under --end_dive, every board"
                               : "");
        if (g_bt_min_col)
            printf("[cfg] backtrack_min_col=%u (only boards whose extension fills columns 1..%u "
                   "of rows %u..14 are written; a partial row whose column 1 cannot reach row 14 is "
                   "cut)\n", g_bt_min_col, g_bt_min_col, g_stop_row + 1);
    }
    if (g_mt_set)
        printf("[cfg] keep_fillable=%d,%d (by matching count: the best %d%% of a configuration's "
               "stop-row boards get their %s, the best %d%% of %s the solid search)\n",
               g_mt_B, g_mt_T, g_mt_B, g_sb_K ? "bands" : g_cb_C ? "centre block" : "extension",
               g_mt_T, g_sb_K ? "its tickets" : g_cb_C ? "its blocks" : "its extended boards");
    if (g_hinges)
        printf("[cfg] emit_hinges=%u (per row r of the search, the rows accepted above it; "
               "the best per row of every %u configurations is written)\n", g_hinges, g_hinges);
    if (g_backtrack_row)
        printf("[cfg] top_dedup=%s\n", !g_top_dedup ? "off" : g_sb_K
               ? "on (a stop-row board with the band cells of an earlier board of the "
                 "configuration, its centre within one cell, is dropped before the search)"
               : g_unlock_right
               ? "on (a stop-row board within one cell of the previous one's top row is "
                 "dropped before its extension)"
               : "on (a stop-row board within one top-row cell of the previous one, its "
                 "columns 1..K the same, is dropped before its extension)");
    if (g_free_top_clue)
        printf("[cfg] free_top_clue=1 (the extension may place the top-left row-13 clue on any "
               "cell; the top-right one is left for the dives)\n");
    if (g_exhaust_inner && g_exin_auto) {
        printf("[cfg] exhaust_inner_color=auto%u (after row %d the beam votes: each board for its N "
               "eligible colours with the fewest faces left, the N most voted marked; from row %d "
               "beam bias lambda=%.3f; by row %u ",
               g_exhaust_inner, EXIN_AUTO_ROW, EXIN_AUTO_ROW + 1,
               g_exin_bias ? g_lambda_exin : 0.0, g_stop_row);
    } else if (g_exhaust_inner) {
        printf("[cfg] exhaust_inner_color=%u (marks the N colours whose edge commitment to bottom + left is "
               "least likely by chance, smallest hypergeometric p; the edges left go to the "
               "right column%s; beam bias lambda=%.3f; by row %u ",
               g_exhaust_inner, g_random_edges ? ", best of K left columns per bottom" : "",
               g_exin_bias ? g_lambda_exin : 0.0, g_stop_row);
    }
    if (g_exhaust_inner) {
        if (!exin_tolS_on()) printf("no stop-row check");
        else if (g_exin_tolS) printf("at most %d marked faces left, edges included", g_exin_tolS);
        else printf("every marked colour used up, inner and edge pieces");
        for (int r = 1; r < (int)g_stop_row; r++)
            if (g_exin_tol[r] >= 0) printf("; row %d %s <= %d", r, g_exin_f[r] ? "faces left" : "residual", g_exin_tol[r]);
        printf(")\n");
    }
    if (g_exhaust)
        printf("[cfg] exhaust_border_color=1 (each random border uses up one frame colour, drawn "
               "per bottom, within the bottom row and column 0 rows 1..%u; a bottom that "
               "cannot is a plain random one)\n", g_stop_row);
    if (g_random_edges && g_backtrack_row && g_extend_nodes && !alt_ext())
        printf("[cfg] random edges: the extension chooses column 0 above row %u\n", g_stop_row);
    if (g_backtrack_row && g_extend_nodes && !g_unlock_right && !alt_ext())
        printf("[cfg] cap_top=%d%s\n", g_cap_top ? 1 : 0,
               g_cap_top ? " (the extension places the top-left border itself: every row-14 cell "
                           "it fills is closed above by a matching top edge, or not filled)" : "");
    if (g_prefix[0])
        printf("[cfg] run prefix: %s (boards are named %s_<config>) -> %s\n",
               g_prefix, g_prefix, g_out_dir);
    if (g_solid) {
        printf("[cfg] solid=%u solid_min=%d (each stop-row board%s, its breaks lifted, gets %u "
               "dives that leave holes rather than breaks, then its 4 best walked by window "
               "refills; fills with >= %d pieces %s)\n", g_solid, g_solid_min,
               g_incomplete_top ? " and partial" : "", g_solid, g_solid_min,
               g_end_dive ? "are dived and written by edges, ids tagged _s<pieces>"
                          : "are written, score = pieces");
        if (g_sb_K)
            printf("[cfg] solid_wall_holes=%d (%s)\n", g_solid_wall, g_solid_wall
                   ? "a ticket whose open cells' walls force that many holes is cut before the solid search"
                   : "off");
        if (g_end_dive && g_end_polish >= 0)
            printf("[cfg] end_polish=%d under --solid: each dived board is then walked over the "
                   "whole board, %d kicks, never worse\n", g_end_polish, g_end_polish);
    }
    if (g_end_dive && !g_solid) {
        printf("[cfg] end_dive=%u (stage 1 %u dives per stop-row board, stage 2 %u more for "
               "boards >= S-4, or the top 10%% if that is under 20%%) emit_score=%d\n",
               g_end_dive, g_end_dive / 10, g_end_dive - g_end_dive / 10, g_emit_score);
        if (g_end_polish >= 0)
            printf("[cfg] end_polish=%d (polish the 32 best dives of each board within 6 "
                   "of S, then %d kick-and-polish rounds over 16 walks)\n",
                   g_end_polish, g_end_polish);
        if (g_corners_on)
            printf("[cfg] corner_seeds=%d (%s)\n", g_corner_seeds, g_corner_seeds
                   ? "each stop-row board with an alive top-corner block also dives up to "
                     "that many copies with a block and its top witnesses fixed in place"
                   : "off");
    }
    printf("[cfg] frac_rand=%.2f parent_cap=%u pool_factor=%u\n",
           g_frac_rand, g_parent_cap, g_pool_factor);
    if (g_clue_mask) {
        /* Which frame, not just which clues. This used to read "(all 4
           orientations)" unconditionally, which --pin_clue would have turned
           into a lie -- and a run in the wrong frame looks exactly like a run
           in the right one, so the banner is the only place it shows. */
        printf("[cfg] clue_center=%d clue_corners=%d ",
               (g_clue_mask & CLUE_CENTER) ? 1 : 0, (g_clue_mask & CLUE_CORNERS) ? 1 : 0);
        if (g_pin_clue) {
            int o = clue_orient_for_pin(g_pin_clue);
            printf("(pin_clue %d: centre clue at %s, row %u col %u; orientation %d of 4) ",
                   g_pin_clue, clue_pin_quadrant_name(g_pin_clue),
                   g_clue[o][0].row, g_clue[o][0].col, o);
        } else {
            printf("(all 4 orientations) ");
        }
        printf("pinned_rows=");
        /* Which rows the clues actually constrain, printed because it is not
           the rows they sit on: a clue pins the row BELOW it too, to the colour
           it will stand on. --clue_corners names cells on row 2 and bites at
           row 1, and a sweep that dies there is otherwise a mystery. */
        const char *sep = "";
        for (int r = 1; r <= (int)g_stop_row; r++)
            if (clue_row_pinned(r)) { printf("%s%d", sep, r); sep = ","; }
        printf("%s (a clue pins its own row and the one below it)\n", *sep ? "" : "none");
    }
    printf("[cfg] lambda_J=%.3f lambda_Maha=%.3f bc_window=%u,%u",
           g_lambda_J, g_lambda_maha, g_bc_nB, g_bc_nC);
    if (g_bc_accept < 1.0) printf(" accept=%.2f", g_bc_accept);
    if (g_backtrack_row && g_bt_factor > 0 && g_lambda_maha != 0.0)
        printf(" roots_Maha=%s", g_root_maha ? "on" : "off");
    printf("\n");
    if (g_corners_on)
        printf("[cfg] lambda_corners=%.3f (score-SD units; %s top-corner blocks)\n",
               g_lambda_corners, (g_clue_mask & CLUE_CORNERS) ? "clue 2x3" : "3-cell");
    if (g_lambda_reserve > 0.0)
        printf("[cfg] lambda_reserve=%.3f (score-SD units per TOP reserve piece placed)\n",
               g_lambda_reserve);
    printf("[cfg] top_bottoms=%ld top_columns=%ld", g_top_bottoms, g_top_columns);
    if (g_time_auto) printf(" time_limit=auto");
    else             printf(" time_limit=%.0fs", g_config_time_sec);
    printf(" wall_time=%.0fs max_emitted=%" PRIu64 " db_file=%s\n",
           g_max_wall_sec, g_max_partials, g_db_file ? g_db_file : "(none)");
    if (g_time_auto)
        printf("[cfg] time_limit auto: %.0fs for the first %d searches, then %g x the upper "
               "bound of the median search (last %d); dive batches per board\n",
               g_time_start, AC_MIN_N, g_time_K, AC_WIN);
    if (g_partial_cap)
        printf("[cfg] max_partials=%" PRIu64 " (%s; --max_emitted counts perfect boards only)\n",
               g_partial_cap, g_end_dive ? "one-break boards dived, at most; past it the search "
               "looks for none" : "partials written, at most; past it the search looks for none");
    printf("[cfg] tau_bottoms=%.2f tau_columns=%.2f bail_columns=%u\n",
           g_tau_bottoms, g_tau_columns, g_bail_columns);
    fflush(stdout);

    double t_start = omp_get_wtime();
    g_t_start = t_start;
    ensure_dir(g_out_dir);
    load_seed_and_catalog(seed_path);
    if (g_mt_set) mt_init();
    build_catalog_indices();
    build_inner_color_totals();
    init_check_inner_faces();
    build_maha_tables();
    build_logtab();
    /* Needs the oriented catalog and nothing else, so it runs BEFORE the build:
       a malformed clue table is then caught in milliseconds rather than after
       eighty seconds of database. */
    init_clue_tables();
    clue_dump_schedule();
    if (g_exhaust_inner) exin_init();
    if (g_blackwood) {
        /* A clue that stays above S keeps each face of c14/c22 it shows, and
           the inner neighbour facing it keeps its matching face: 2 per face. */
        int need = 0;
        for (int o = 0; o < 4; o++) {
            if (!(g_clue_orients & (1u << o))) continue;
            int n = 0;
            for (int c = 0; c < CLUE_N; c++) {
                if (!((c == 0) ? (g_clue_mask & CLUE_CENTER) : (g_clue_mask & CLUE_CORNERS))) continue;
                if ((int)g_clue[o][c].row <= (int)g_stop_row) continue;
                const int pc = g_clue[o][c].piece;
                const int f[4] = { g_seed_top[pc], g_seed_right[pc], g_seed_bottom[pc], g_seed_left[pc] };
                for (int d = 0; d < 4; d++) n += 2 * ((f[d] == BW_C1) + (f[d] == BW_C2));
            }
            if (n > need) need = n;
        }
        if (need > g_exin_tolS)          /* the default already counts them (bw_default_checks) */
            fatal("--blackwood with these clues: the clues above row %u keep %d faces of c%d/c%d there, "
                  "so --exhaust_check %u:K needs K >= %d (got %d)", g_stop_row, need, BW_C1, BW_C2,
                  g_stop_row, need, g_exin_tolS);
        printf("[cfg] blackwood=1 (marks c%d c%d = Blackwood's 10 16; checks %s", BW_C1, BW_C2,
               g_exin_ck_default ? "by stop row:" : "as given:");
        int k = 0;
        for (int r = 1; r <= (int)g_stop_row; r++)
            if (g_exin_tol[r] >= 0) printf("%s%d:%s%d", k++ ? "," : " ", r, g_exin_f[r] ? "f" : "", g_exin_tol[r]);
        if (!k) printf(" none");
        if (need) printf(" (the clues above row %u keep up to %d of the faces)", g_stop_row, need);
        printf("; stop_row %u; backtrack_min_col %u; end_dive %u end_polish %d; parent_cap %u; "
               "explicit flags win)\n", g_stop_row, g_bt_min_col, g_end_dive, g_end_polish, g_parent_cap);
    }
    ext_fix_init();
    if (g_unlock_right || alt_ext()) lx_init();
    if (alt_ext()) sb_init();
    if (g_random_edges) g_edge_left_n = edge_left_pool(&g_edge_left);
    {   /* --cap_top: the frame-up edges, by the inner colour they show down */
        const int n = edge_up_pool(&g_edge_up);
        for (int k = 0; k < n; k++) {
            const int c = g_edge_up[k].bottom;
            g_up_by_in[c][g_up_by_in_n[c]++] = (uint8_t)k;
        }
    }
    if (g_exhaust) {
        /* Before the database: a pin set that rules every colour out is caught
           in milliseconds, and no draw is ever wasted on an impossible colour. */
        finalize_fixed_corners();
        printf("[cfg] exhaust colours possible:");
        for (int c = 1; c <= MAX_EDGE_SIDE_COLOR; c++)
            if (exhaust_colour_possible(c, g_exhaust_rows)) {
                g_exhaust_ok[g_exhaust_ok_n++] = c;
                printf(" c%d%s", c, c == 2 ? " (accepted 1 in 5)" : "");
            }
        printf("%s\n", g_exhaust_ok_n ? "" : " none");
        if (!g_exhaust_ok_n)
            fatal("--exhaust_border_color: no frame colour can be used up with these corners "
                  "within the bottom row and left rows 1..%u", g_stop_row);
    }

    /* Clue pieces leave the DATABASE, so no chain can hold one and the search
       never rejects a chain for colliding with a clue.

       Set AFTER build_inner_color_totals: g_inner_color_total must stay the
       WHOLE inner set. A clue piece is still placed on the board and consumed
       there, so subtracting it from the totals leaves parity_ok's
       S = total - consumed - required short by that piece's half-edges, which
       flips S's parity and rejects perfectly sound boards.

       Set BEFORE the cache is consulted: the exclude hash is what stops a clue
       cache being reused for a normal run, and back. */
    if (g_clue_mask) {
        for (int k = 0; k < CLUE_N; k++) {
            bool is_center = (k == 0);
            if (is_center ? !(g_clue_mask & CLUE_CENTER) : !(g_clue_mask & CLUE_CORNERS)) continue;
            for (int o = 0; o < 4; o++) used_set(g_db_exclude, g_clue[o][k].piece);
        }
    }

    /* On a cache hit db_cache_load also fills the fan-out table and ranking
       totals from its index table, so no arena page is touched at startup. */
    bool cache_hit = g_db_file && db_cache_load(g_db_file);
    if (!cache_hit) {
        printf("[init] Building DB inner (2 passes)...\n"); fflush(stdout);
        build_db_inner();
        build_fanout_inner();
        sort_db_by_fanout();
        if (g_db_file) db_cache_save(g_db_file);
    }
    verify_segment_enumerator();
    verify_column_rotation();

    if (g_free_edges) {                       /* edge cells are border-independent */
        build_edge_terminal_pool();
        build_db_edge_and_sort();
    }

    char ckpath[1024];
    snprintf(ckpath, sizeof ckpath, "%s/sweep_checkpoint.txt", g_out_dir);
    if (resume) read_checkpoint(ckpath);

    BeamCtx ctx; beam_ctx_alloc(&ctx);
    Scratch **scratch = xmalloc((size_t)g_nthreads * sizeof(Scratch *));
    for (int t = 0; t < g_nthreads; t++) { scratch[t] = xmalloc(sizeof(Scratch)); memset(scratch[t], 0, sizeof(Scratch)); }

    signal(SIGINT, handle_stop); signal(SIGTERM, handle_stop);
    if (dive_form()) {
        DvParams dp = {
            .dives = g_end_dive, .emit_score = g_emit_score, .polish = g_end_polish,
            .corner_seeds = g_corner_seeds, .seed_corners = g_corners_on,
            .master_seed = g_master_seed,
            .max_written = g_partial_cap ? 0 : g_max_partials,   /* else per batch: dive_config */
            .deadline = g_max_wall_sec > 0.0 ? t_start + g_max_wall_sec : 0.0,
            .threads = g_nthreads, .stop = &g_stop,
        };
        dv_init(&dp);
        dv_set_row_hook(dive_row_written);
        if (g_solid) dv_solid(true, g_solid_min, g_solid);
    }
    hg_start();
    double t_sweep0 = omp_get_wtime();
    double init_s = t_sweep0 - t_start;

    if (g_random_edges) {
        /* Random-border sweep: no rotation CSV. --samples random bottoms,
           --top_columns random left columns per bottom, each border the best of
           RANDOM_SIDE_SAMPLES fan-out-ranked samples (--top_bottoms is moot:
           every sampled bottom is used). No (bottom, column) pair runs twice
           (border_seen). No checkpoint: borders are not re-derivable, so a run
           is continued simply by starting another. */
        printf("\n========== random borders ==========\n");
        size_t run_b = (g_samples == 0) ? SIZE_MAX : g_samples;
        size_t run_l = g_top_columns  >= 1 ? (size_t)g_top_columns : 1;
        char nb[24] = "unlimited";
        if (g_samples) snprintf(nb, sizeof nb, "%zu", run_b);
        printf("[sweep] random mode: %s bottoms x %zu lefts (best of %d samples each)\n",
               nb, run_l, RANDOM_SIDE_SAMPLES); fflush(stdout);

        finalize_fixed_corners();          /* validate/resolve any pinned corners */
        htable_init();
        if (g_incomplete_top) partial_dedup_init();
        char comp_path[1024];
        snprintf(comp_path, sizeof comp_path, "%s/beam_completions_random_%u.csv", g_out_dir, g_stop_row);
        g_completions_fp = open_completions(comp_path);
        printf("[out] completions -> %s (append)\n", comp_path);
        manifest_add(comp_path);
        if (g_incomplete_top) {
            char part_base[1024];
            snprintf(part_base, sizeof part_base,
                     "%s/beam_completions_random_%u", g_out_dir, g_stop_row);
            partial_outputs_open_base(part_base);
        }
        fflush(stdout);
        g_solution_idx = 0;

        RNG srng = rng_for(g_master_seed, 0xB07D0135u, 0, 0);
        BottomOrder bot; LeftOrder lft;
        if (g_exhaust_inner && getenv("E555_EXIN_MEASURE"))
            exin_measure(&srng, atol(getenv("E555_EXIN_MEASURE")));
        for (size_t bi = 0; bi < run_b && !g_stop; bi++) {
            if (g_exhaust) {
                if (!sample_exhaust_bottom(&srng, &bot))
                    fatal("random bottom sampling failed; seed edge pool too constrained");
            } else if (!sample_random_bottom(&srng, g_tau_bottoms, &bot))
                fatal("random bottom sampling failed; seed edge pool too constrained");
            validate_color_constants();
            g_border_stats.bottoms_ranked++;
            uint32_t barren = 0;            /* consecutive columns that emitted nothing */
            for (size_t li = 0; li < run_l && !g_stop; li++) {
                if (g_max_wall_sec > 0.0 && omp_get_wtime() - t_start >= g_max_wall_sec) { printf("[sweep] max_wall reached.\n"); g_stop = 1; break; }
                if (partials_budget_spent()) { partials_budget_announce(); break; }
                bool got_left = false, out_of_columns = false;
                double clue_t0 = omp_get_wtime();
                /* --exhaust_inner_color: of g_exin_K left columns that pass
                   the usual tests, keep the one with the smallest score
                   (sum of the marked colours' log p, exin_pick), the
                   first drawn on ties (no randomness of its own, so tau 0
                   runs repeat). Without the flag want is 1 and the loop is the
                   plain one, draw for draw. */
                const bool exin_left = g_exhaust_inner && !g_exin_auto;   /* auto: marks come later */
                const unsigned want = exin_left ? (unsigned)g_exin_K : 1u;
                unsigned left_tries = ((g_clue_mask & CLUE_CORNERS) ? 64u : 1u) * want;
                unsigned dup = 0, got = 0;
                double best_sc = DBL_MAX;
                int best_dn = 0;                /* its D_N: 100 per colour short of N */
                uint64_t bkey = 0, best_key = 0;
                LeftOrder best_lft;
                for (unsigned tr = 0; tr < left_tries && got < want; ) {
                    if (!sample_random_left(&srng, g_tau_columns, &bot, &lft)) break;
                    bkey = border_key(&bot, &lft);
                    if (border_seen(bkey)) {
                        /* A border this run already searched: draw again. After
                           BORDER_REPEAT_TRIES repeats the exhaust colour's columns
                           are spent for this bottom, so its columns are drawn
                           plain from here; with nothing left to drop, the bottom
                           is left. */
                        g_border_stats.columns_repeated++;
                        if (++dup < BORDER_REPEAT_TRIES) continue;
                        if (got_left) break;    /* keep the best found so far */
                        if (g_exhaust_colour) {
                            g_exhaust_colour = 0;
                            g_border_stats.plain_fallbacks++;
                            dup = 0;
                            continue;
                        }
                        out_of_columns = true;
                        break;
                    }
                    tr++;
                    g_border_stats.columns_ordinary_viable++;
                    if (row1_corner_compatible(&bot, &lft)) {
                        g_border_stats.columns_clue_compatible++;
                        got_left = true;
                        got++;
                        if (exin_left) {
                            int dn;
                            const double sc = exin_score(&bot, &lft, &dn);
                            if (sc < best_sc) { best_sc = sc; best_dn = dn; best_key = bkey; exin_keep_left(&lft, &best_lft); }
                        }
                    }
                }
                if (exin_left && got_left) { lft = best_lft; bkey = best_key; }
                if (g_blackwood && got_left && best_dn >= 100) {
                    /* c14 or c22 has more edges on the left column above the stop
                       row than its tolerance on every column drawn: the stop row
                       can never pass, so the configuration is not run. */
                    g_exin.bw_skipped++;
                    continue;
                }
                g_border_stats.clue_seconds += omp_get_wtime() - clue_t0;
                if (out_of_columns) { g_border_stats.bottoms_left++; break; }
                if (!got_left) {
                    g_border_stats.bottoms_no_clue_column++;
                    if (g_verbose)
                        fprintf(stderr, "[warn] no clue-compatible left column sampled "
                                "for random bottom %zu\n", bi);
                    break;
                }
                g_border_stats.columns_run++;
                border_seen_add(bkey);
                if (getenv("E555_BORDER_KEYS")) fprintf(stderr, "[bkey] %016" PRIx64 "\n", bkey);
                if (g_exhaust) g_exhaust_cfgs[g_exhaust_colour]++;
                g_cur_bottom = &bot;
                g_cur_left   = &lft;
                snprintf(g_config_id_str, sizeof g_config_id_str, "rndb%zul%zu", bi, li);
                set_board_id();
                uint64_t cfg_hash = splitmix64(g_master_seed
                                    ^ (fnv1a_str(g_config_id_str) * 0x9E3779B97F4A7C15ULL));

                g_emit_count = 0; memset(g_emit_htable, 0, g_emit_htable_sz*sizeof(uint64_t));
                g_sb_twin_gen = cfg_hash;
                g_bt_run.cfg_found = g_bt_run.cfg_dup = g_bt_run.cfg_mincol = 0;
                g_bt_run.cfg_near_dup = g_bt_run.cfg_root_rep = g_bt_run.cfg_cut_score = 0;
                g_bt_run.cfg_ext_max = 0;
                if (g_incomplete_top) partial_config_reset();
                g_solid_dropped = 0;
                double tc0 = omp_get_wtime();
                double slice_end = cfg_slice_end(tc0, t_start);

                sweep_head();
                BeamResult br = beam_search_config(&ctx, scratch, cfg_hash, slice_end);
                cfg_time_done(&br, omp_get_wtime() - tc0);
                const uint64_t w0 = dv_written();
                g_dive_cfg_undived = 0;
                if (dive_form()) dive_config();
                cfg_count_written(w0);
                hg_config_done();
                { char grp[64]; snprintf(grp, sizeof grp, "rndb%zu", bi);
                  sweep_report(grp, (long)li, &br, omp_get_wtime()-tc0); }
                cfg_time_show();
                if (g_completions_fp) fflush(g_completions_fp);
                partial_outputs_flush();
                partials_budget_announce();
                barren = (g_emit_count + g_part_count[PART_AB]
                          + g_part_count[PART_AC] + g_part_count[PART_BC]
                          + g_part_count[PART_BRK] > 0)
                         ? 0 : barren + 1;
                if (g_bail_columns && barren >= g_bail_columns) {
                    sweep_flush();
                    if (g_verbose) {
                        printf("[bail] rndb%zu: %u column(s) in a row emitted nothing, "
                               "moving to the next bottom\n", bi, barren);
                        fflush(stdout);
                    }
                    break;
                }
            }
            sweep_flush();      /* never straddle a bottom */
        }
    } else
    for (uint32_t cur_row = g_start_row; cur_row < g_start_row + g_num_rows; cur_row++) {
        if (g_stop) break;
        {
            const double el = omp_get_wtime() - t_start;
            printf("\n========== border row %u   run %.0f s = %.1f min ==========\n",
                   cur_row, el, el / 60.0);
            fflush(stdout);
        }

        uint8_t spins[NUM_PIECES];
        if (!read_one_border_row(csv_path, cur_row, spins)) { printf("[sweep] border row %u not found; stopping.\n", cur_row); break; }
        /* The row as the file has it, with its Stage A comment, so the log alone
           is enough to rebuild the rotations file. */
        {
            char *row_txt, *cmt_txt;
            if (read_border_row_text(csv_path, cur_row, &row_txt, &cmt_txt)) {
                printf("[border] %s row %u, as in the file:\n", csv_path, cur_row);
                if (cmt_txt) printf("%s\n", cmt_txt);
                printf("%s\n", row_txt);
                fflush(stdout);
            }
            reserve_row(cur_row, cmt_txt, spins);
            free(row_txt); free(cmt_txt);
        }
        memcpy(g_spin, spins, sizeof g_spin);

        classify_deal_from_rotations();
        build_top_border_demands();
        if (!g_free_edges) { build_edge_terminal_pool(); build_db_edge_and_sort(); }
        validate_color_constants();
        if (g_corners_on) {
            /* A clue frame whose corner has no legal block can never be closed;
               a border row with no such frame at all is skipped outright. */
            char lab[48]; snprintf(lab, sizeof lab, "border row %u", cur_row);
            if (!tc_build(g_clue_orients, (g_clue_mask & CLUE_CORNERS) != 0, lab)) {
                printf("[corner] border row %u: a top corner has no legal block in any "
                       "allowed clue frame -- no board from it can close, skipping the row\n",
                       cur_row);
                fflush(stdout);
                g_tc_skipped++;
                continue;
            }
        }

        enumerate_bottoms();
        enumerate_lefts();
        /* Separate streams per border row, so the bottoms drawn for one row do
           not depend on how many columns the previous row happened to enumerate. */
        RNG brng = rng_for(g_master_seed, cur_row, 0xB0770D15u, 0);
        rank_bottoms(g_tau_bottoms, &brng);

        size_t nb = g_bottom_n, nl = g_left_n;
        corner_compat_cache_init(nb);
        size_t run_b = (g_top_bottoms >= 1 && (size_t)g_top_bottoms < nb) ? (size_t)g_top_bottoms : nb;
        size_t cap_l = (g_top_columns >= 1 && (size_t)g_top_columns < nl) ? (size_t)g_top_columns : nl;
        printf("[sweep] bottoms=%zu (run %zu)  left-cols=%zu enumerated, up to %zu per bottom\n",
               nb, run_b, nl, cap_l); fflush(stdout);
        if (nb == 0 || nl == 0) fatal("no border configs for row %u", cur_row);

        htable_init();
        if (g_incomplete_top) partial_dedup_init();
        if (g_completions_fp) { dv_flush(g_completions_fp); fclose(g_completions_fp); }
        partial_outputs_close();
        char comp_path[1024];
        snprintf(comp_path, sizeof comp_path, "%s/beam_completions_%u_%u.csv", g_out_dir, cur_row, g_stop_row);
        g_completions_fp = open_completions(comp_path);
        printf("[out] completions -> %s (append)\n", comp_path);
        manifest_add(comp_path);
        if (g_incomplete_top) {
            char part_base[1024];
            snprintf(part_base, sizeof part_base,
                     "%s/beam_completions_%u_%u", g_out_dir, cur_row, g_stop_row);
            partial_outputs_open_base(part_base);
        }
        fflush(stdout);

        size_t start_bi = 0, start_li = 0;
        if (g_resume_active && cur_row == g_start_row) { start_bi = g_resume_bi; start_li = g_resume_li; g_solution_idx = g_resume_sol_idx; }
        else g_solution_idx = 0;

        for (size_t bi = start_bi; bi < run_b && !g_stop; bi++) {
            char blab[56];
            snprintf(blab, sizeof blab, "r%ub%zu", cur_row, bi);
            /* A column's rank is conditional on the bottom (left_rank_of), so the
               ranking belongs here, not once per border row. Its stream is keyed
               by bi so each bottom draws its own and --resume re-derives the same
               ordering for the bottom it re-enters. */
            RNG lrng = rng_for(g_master_seed, cur_row, 0x1EF7C015u, (uint32_t)bi);
            size_t distinct = 0;
            size_t ordinary_viable = rank_lefts(&g_bottoms[bi], g_tau_columns, &lrng, &distinct);
            double clue_t0 = omp_get_wtime();
            size_t viable = clue_filter_ranked_lefts(bi, &g_bottoms[bi], ordinary_viable);
            g_border_stats.clue_seconds += omp_get_wtime() - clue_t0;
            size_t run_l = viable < cap_l ? viable : cap_l;
            g_border_stats.columns_run += run_l;
            if (g_verbose) {
                printf("[rank] %s: columns %zu -> %zu ordinary -> %zu clue-compatible, "
                       "%zu distinct ordinary rank(s), run %zu\n",
                       blab, nl, ordinary_viable, viable, distinct, run_l);
                fflush(stdout);
            }
            if (run_l == 0) {                /* no column completes row 1 with it */
                write_checkpoint(ckpath, cur_row, (uint32_t)(bi+1), 0);
                continue;
            }
            uint32_t barren = 0;            /* consecutive columns that emitted nothing */
            for (size_t li = (bi == start_bi ? start_li : 0); li < run_l && !g_stop; li++) {
                if (g_max_wall_sec > 0.0 && omp_get_wtime() - t_start >= g_max_wall_sec) { printf("[sweep] max_wall reached.\n"); g_stop = 1; break; }
                if (partials_budget_spent()) { partials_budget_announce(); break; }
                g_cur_bottom = &g_bottoms[bi];
                g_cur_left   = &g_lefts[li];
                snprintf(g_config_id_str, sizeof g_config_id_str, "%sl%zu", blab, li);
                set_board_id();
                uint64_t cfg_hash = splitmix64(g_master_seed
                                    ^ (fnv1a_str(g_config_id_str) * 0x9E3779B97F4A7C15ULL));

                g_emit_count = 0; memset(g_emit_htable, 0, g_emit_htable_sz*sizeof(uint64_t));
                g_sb_twin_gen = cfg_hash;
                g_bt_run.cfg_found = g_bt_run.cfg_dup = g_bt_run.cfg_mincol = 0;
                g_bt_run.cfg_near_dup = g_bt_run.cfg_root_rep = g_bt_run.cfg_cut_score = 0;
                g_bt_run.cfg_ext_max = 0;
                if (g_incomplete_top) partial_config_reset();
                g_solid_dropped = 0;
                double tc0 = omp_get_wtime();
                double slice_end = cfg_slice_end(tc0, t_start);

                BeamResult br = beam_search_config(&ctx, scratch, cfg_hash, slice_end);
                cfg_time_done(&br, omp_get_wtime() - tc0);
                const uint64_t w0 = dv_written();
                g_dive_cfg_undived = 0;
                if (dive_form()) dive_config();
                cfg_count_written(w0);
                hg_config_done();
                sweep_report(blab, (long)li, &br, omp_get_wtime()-tc0);
                cfg_time_show();
                if (g_completions_fp) fflush(g_completions_fp);
                partial_outputs_flush();
                partials_budget_announce();
                /* A config cut short by --wall_time or a signal before it wrote
                   anything is not done: the checkpoint stays on it, so --resume
                   runs it again. One that did write is kept as done, so a resume
                   never appends its boards twice. */
                const bool cut = !strcmp(br.reason, "interrupted") ||
                                 (!strcmp(br.reason, "time") && g_max_wall_sec > 0.0 &&
                                  omp_get_wtime() - t_start >= g_max_wall_sec);
                size_t wrote = g_emit_count;
                for (int k = 0; k < PART_N; k++) wrote += g_part_count[k];
                const bool redo = cut && wrote == 0;
                write_checkpoint(ckpath, cur_row, (uint32_t)bi, (uint32_t)(redo ? li : li + 1));
                barren = (g_emit_count + g_part_count[PART_AB]
                          + g_part_count[PART_AC] + g_part_count[PART_BC]
                          + g_part_count[PART_BRK] > 0)
                         ? 0 : barren + 1;
                if (g_bail_columns && barren >= g_bail_columns) {
                    sweep_flush();
                    if (g_verbose) {
                        printf("[bail] %s: %u column(s) in a row emitted nothing, "
                               "moving to the next bottom\n", blab, barren);
                        fflush(stdout);
                    }
                    /* Point the checkpoint at the next bottom, not at the column
                       we stopped on -- otherwise --resume walks back into the
                       bottom we just abandoned and undoes the saving. */
                    write_checkpoint(ckpath, cur_row, (uint32_t)(bi+1), 0);
                    break;
                }
            }
            sweep_flush();      /* never straddle a bottom, or the next [rank] */
        }
        g_resume_active = false;
    }

    sweep_flush();
    if (g_completions_fp) dv_flush(g_completions_fp);
    hg_finish();
    double wall = omp_get_wtime() - t_start;
    print_summary(wall, init_s, omp_get_wtime() - t_sweep0);
    if (g_completions_fp) fclose(g_completions_fp);
    partial_outputs_close();
    /* After the closes: the manifest reports which files GREW, so their buffers
       have to have reached the disk before it stats them. */
    manifest_write(g_out_dir);
    return 0;
}
