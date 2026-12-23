/*
 * E555_roundhouse.c -- deterministic width-W border-strip search.
 *
 * The solver keeps a validated interior structure, frees selected border bands,
 * and rebuilds one W-piece level at a time.  In every internal frame a round
 * searches the W rightmost columns from frame bottom to frame top; rotation and
 * mirroring map that one implementation onto the requested input-board sides.
 *
 * A normal level contains W-1 inner pieces and one edge terminal.  Its exposed
 * top colors form a signature with 17^(W-1)*5 states.  Before the final side,
 * and when an explicit final endpoint is requested, a color oracle rejects
 * signatures that cannot reach that endpoint.  An unrestricted final side
 * instead uses a maximum-reachable-depth oracle: branches need not reach the
 * far border, but branches that cannot beat the deepest board already found
 * are skipped; every board that ties it is counted.  DFS always enforces
 * piece uniqueness.  Every record caches its successor signature and its piece
 * ids, so the hot loop decodes only records that survive both tests.
 *
 * Lazy oracle
 *   Oracle states are evaluated on demand, depth first, and memoised with a
 *   generation per level.  A later round is entered once per completion of the
 *   round before, and only the walls of its first levels change between
 *   entries, so only those levels are invalidated.  The closure seed is
 *   computed against the pieces kept at the start of the board, a sound
 *   superset that is identical between entries.
 *
 * Geometry
 *   rounds 1..3 use nested right/top/left bands around a rectangular core.
 *   rounds 4 keeps only the centred core.  Round 1 runs beside it, starting
 *   from every record that fits next to its corner (an open start, best
 *   closure first); rounds 2 and 3 start at a corner; round 4 fills the whole
 *   last band and closes the corner under round 1's first level.  Rounds 1 and
 *   2 end only where the next round can get past its corner (corner oracle),
 *   and round 4 tries the deepest-reaching records first.
 *   A final side that ends on a closing corner also grows back from it, from
 *   every node of the search from its start (far_run; --one_end: not); the
 *   depth bound adds what the far end can place. With --keep_base, round 4
 *   first lifts the W x W block over the base and searches it again.
 *
 * Sampling
 *   --trim (4 rounds) replaces the search of rounds 1..3 by beams, and runs
 *   round 4 exactly from each set of sides they complete. A level is scored by
 *   its colours before it is placed, and a board keeps only its best few. Bare
 *   --trim repeats: the first beam keeps the input's own sides, each later one
 *   adds a little noise to the scores and so completes others, until the time
 *   is over or nothing new completes. Without --rotate, round 4 is each
 *   board's emptiest side.
 *
 * No edge
 *   --no_edge takes the 60 frame pieces off and leaves their cells empty. A
 *   level is W-1 inner pieces (its records carry a dummy terminal, NO_PIECE,
 *   that is never placed), and a side runs from frame row 1 to 14. Its first and
 *   its closing row are any chain of inner pieces that fits the wall, whatever
 *   colours it shows to the frame.
 *
 * Direction
 *   --ccw is the native traversal. --cw mirrors seed and board, runs the same
 *   frame search, then mirrors output back.
 *
 * Hold mode
 *   For rounds 1..3, --hold_band retains occupied cells in the half of the
 *   final side opposite the current traversal and searches the other half.
 *   The retained half is a ceiling, not a required endpoint.  Held cells are
 *   checked again at output; a change is a fatal invariant failure.  A
 *   mismatched open seam is emitted with the `j` provenance tag.
 *
 * Ties
 *   A search counts every board at its deepest reach and keeps a uniform
 *   sample (reservoir) of them.  --ties N picks from it the first found, then
 *   repeatedly the board farthest (most pieces placed differently) from those
 *   picked, among those --tie_depth apart from all of them.
 *
 * Passes
 *   --passes N is a large-neighbourhood search over the frame, as a
 *   tree: each later pass starts one search from every tie of each search of
 *   the pass before, reverses the spiral and keeps the same final side, with
 *   the rounds of pass 1 and --hold_band (rounds 1..3).  A branch stops after
 *   two passes without a gain.  Searches with the same kept region are made
 *   once.
 *
 * Columns
 *   --columns is a separate mode on the same frame transform: a window of W
 *   columns slides across the frame one column at a time; each window is freed
 *   from frame row 0 up and refilled exhaustively, columns ending at their own
 *   heights, never lower than they started, and replaces the original only
 *   with more pieces. One board per input, one board per thread.
 *   --columns a,b,.. visits only the windows starting at those frame columns,
 *   in that order. --breaks N lets each column hold N breaks on the left or
 *   bottom sides of its pieces: each window is searched without new breaks,
 *   then with them.
 *   --reflow frees the same windows but writes every exact re-tiling of their
 *   cells (same cells, same score) with the freed and off-board pieces, each
 *   distinct board once; --ties N caps them per input, --tie_depth D keeps
 *   those changing a cell D or more rows below its column's top.
 *
 * Parallelism
 *   With more searches in a pass than threads every thread runs its own (its
 *   own database, oracles and DFS).  With fewer, they run one at a time: the
 *   database and the oracle sweeps use every thread, and round 1 is split into
 *   many subtrees that the threads take dynamically, sharing the deepest depth
 *   and the tie sample.  Thread scheduling can change which tied boards are kept.
 *
 * Input/output
 *   CSV readers use the final 512 fields as pos[256],rot[256], so leading legacy
 *   metadata is allowed.  The third positional argument is the output CSV file;
 *   it is replaced at startup and receives every emitted board, restored to the
 *   input orientation as canonical 514-field rows.  The output file's directory
 *   also receives the usual outputs.txt manifest.  Normal stdout is a [cfg]
 *   header, one [board] line per input and a summary.
 *
 * Build
 *   gcc -Wall -Wextra -O3 -march=native -fopenmp \
 *       E555_database.c E555_roundhouse.c -o E555_roundhouse -lm
 */

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <math.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <time.h>
#include <limits.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <omp.h>

#include "E555_database.h"

#define MAX_W        5
#define MAX_LEVEL    16                 /* frame rows 0..15 */
#define MAX_ROUNDS   4
#define NRD          (MAX_ROUNDS+2)
#define NLV          (MAX_LEVEL+2)
#define HOLD_SPLIT   8                  /* keep the far half of the final side */
#define MAX_PASSES   64
#define CHECK_EVERY  4096u              /* DFS records between clock checks */

/* -- Command line ----------------------------------------------------------- */

static const char *g_out_path  = NULL;
static char     g_out_dir[PATH_MAX];   /* parent directory; holds outputs.txt */
static char     g_manifest_path[PATH_MAX];
static uint32_t o_line_first   = 0;     /* --start_row */
static uint32_t o_line_count   = 0;     /* --num_rows; 0 = every remaining line */
static int      o_W            = 4;     /* --strip_width, 0 = narrowest usable */
static int      o_rounds       = 3;
static int      o_rotate       = 1;
static bool     o_reverse      = false; /* --cw for pass 1 */
static bool     o_hold_band    = false;
static bool     o_keep_base    = false; /* --keep_base: --rounds 4 keeps the input's base */
static bool     o_one_end      = false; /* --one_end: the final side grows from its start only */
static uint32_t o_trim         = 0;     /* --trim N: one beam of N through rounds 1..3, 0 = exact */
#define TRIM_AUTO      UINT32_MAX       /* bare --trim: beams until the time is over */
#define TRIM_SEC       180.0            /* bare --trim: the default --time_limit */
#define TRIM_QUICK     1000             /* its first beam, which keeps the input's own path */
#define TRIM_WIDTH     10000            /* its other beams: boards kept per level */
#define TRIM_KIDS      16               /* children kept per board in a full layer */
#define TRIM_CORNER    100              /* 1 board in TRIM_CORNER goes round a corner, */
#define TRIM_CORNER_MIN 50              /* but at least this many */
#define TRIM_NOISE     0.1f             /* the random part of a rank (Gumbel scale) */
#define TRIM_DRY       2                /* beams in a row that complete no new sides: stop */
static int      o_no_edge      = 0;     /* --no_edge: 1 = the frame cells stay empty */
static bool     o_emit_any     = false; /* --emit_any: write results below the input too */
static int      o_passes       = 1;
static bool     o_columns      = false; /* --columns: slide a W-column window */
static bool     o_reflow       = false; /* --reflow: every re-tiling of each window */
#define CX_MAX_LIST 64
static int      o_cols[CX_MAX_LIST];    /* --columns a,b,..: the window starts */
static int      o_ncols        = 0;     /* 0: the full sweep */
static bool     o_W_set = false, o_rotate_set = false, o_time_set = false, o_tie_depth_set = false,
                o_ties_set = false;
static int      g_stop_level   = -1;    /* --stop_row, -1 = the strip's last */
static int      g_pin_corner[4] = { -1, -1, -1, -1 };   /* BL BR TL TR (input) */
static uint32_t g_ties         = 1;     /* boards to emit at the deepest reach (--reflow: per input, 0 = all) */
static uint32_t g_tie_depth    = 2;     /* changed chain levels behind the frontier */
static uint32_t g_tie_pool     = 1024;  /* ties sampled per search for the selection */
static int      g_max_breaks   = 0;     /* --breaks: greedy fill budget */
static double   g_config_time_sec = 600.0;
static double   g_max_wall_sec = 0.0;
static uint64_t g_max_boards   = 0;

/* Corner roles, indexed as g_pin_corner: 0=BL 1=BR 2=TL 3=TR, in the INPUT
   board's coordinates (cell (0,0), (0,15), (15,0), (15,15)). */
static const char *k_corner_name[4] = { "BL", "BR", "TL", "TR" };

/* -- Run-wide state --------------------------------------------------------- */

static bool     g_reverse = false;      /* direction of the pass in progress */
static FILE    *g_out_fp = NULL;
static uint64_t g_emitted = 0;          /* rows written (atomic) */
static double   g_t_start = 0.0;
static volatile sig_atomic_t g_stop = 0;
static void handle_stop(int sig) { (void)sig; g_stop = 1; }
static int      g_pass = 1;             /* pass in progress */
static bool     g_split = false;        /* this pass splits each board's search */

/* Progress (--verbose): one line a minute from whichever thread notices. */
static double   g_next_progress = 0.0;
static uint64_t g_nodes_all = 0;        /* atomic, flushed every CHECK_EVERY */
static uint32_t g_boards_done = 0, g_boards_total = 0;
static int      g_best_gain = INT_MIN;  /* best pieces added by any board */
static uint64_t g_board_serial_seq = 0; /* database builds, atomic */

static struct {
    uint32_t boards, searched, dup, skip;             /* pass 1 */
    uint32_t done, budget, stopped, later_skip;       /* board-passes */
    uint32_t gain_pos, gain_zero, gain_neg;           /* final board vs input */
    uint32_t stuck_round[NRD];      /* pass ended without completing round r */
    uint32_t skip_why[4];           /* empty cell, break, misfit, other */
    uint32_t hold_passes, later_dup;  /* later passes: held band, DUP */
    uint32_t db_how[4];             /* databases reused, built, filtered, family built */
    uint64_t trim_beams, trim_sides;    /* --trim: beams run, sets of sides 1..3 completed */
    uint32_t trim_from[2];          /* bare --trim: results from the first beam, from later ones */
    uint32_t trim_stop[4];          /* bare --trim: why the sampling stopped */
    uint64_t nodes;
    uint64_t emit_solved, emit_deepest, emit_joined, emit_filled, emit_input, emit_reflow;
    uint64_t emit_twin, emit_below;     /* rows not written: repeats, below the input */
    double   db_sec, oracle_sec, search_sec;
    int      best_placed, best_score; uint32_t best_line; char best_id[256];
} g_stats;

/* Input-board side corresponding to frame-right in each rotation. Under --cw
   the frame is a mirror image of the input, which swaps LEFT and RIGHT. */
static const char *k_side_name[4]     = { "RIGHT", "TOP", "LEFT", "BOTTOM" };
static const char *k_side_name_rev[4] = { "LEFT", "TOP", "RIGHT", "BOTTOM" };
static int side_index(bool rev, int rotate, int round) {
    /* Index into k_side_name of the physical side, so CW and CCW compare. */
    int k = (rotate + round - 1) & 3;
    if (!rev) return k;
    return k == 0 ? 2 : k == 2 ? 0 : k;
}
static const char *side_text(bool rev, int rotate, int round) {
    return (rev ? k_side_name_rev : k_side_name)[(rotate + round - 1) & 3];
}

/* -- Types ------------------------------------------------------------------ */

typedef struct {
    int pos[NUM_PIECES], rot[NUM_PIECES];
    uint16_t order[NUM_PIECES];
    int placed;
    int far_from;                       /* order of the first far-end piece, 0 = none */
} Snap;

/* A board in the user's orientation, compact, for the per-board pool. */
typedef struct {
    int16_t pos[NUM_PIECES];
    uint8_t rot[NUM_PIECES];
    int     placed, score, breaks;
    int     inner;                      /* matches between inner cells, 364 = all */
    uint8_t pass;
    char    tag;                        /* d deepest, s solved, j hold join, f fill, i input */
} UBoard;

typedef struct {
    uint16_t pid[MAX_W];
    uint8_t  spin[MAX_W];
    uint32_t sig;                       /* tops (level 0) or bottoms (closure) */
    uint8_t  reach;                     /* relaxed levels including level 0; of a closing chain
                                           (--no_edge): the levels the far end can place from it */
} BorderChain;

/* The width-W chain database. A chain is (W-1) inner pieces plus one frame-right
 * edge terminal. A cell is keyed by the color exposed to the chain's left plus
 * the W colors it presents downward, the last a frame-interface color (1..5).
 * Records pack to (W-1)*lb_bits + term_bits bits. Every record also caches its
 * successor signature (succ) and its W piece ids (pids). */
typedef struct {
    int       W;
    uint32_t  nsig;                     /* 17^(W-1) * 5 */
    uint64_t  ncell;                    /* 17 * nsig */
    Cell    **cells;
    uint8_t  *arena;  size_t arena_bytes;
    uint32_t *rec_off;                  /* cell -> first record index */
    uint32_t *succ;   size_t succ_bytes;
    uint8_t  *pids;   size_t pids_bytes;
    int       lb_bits, term_bits, rec_bytes;
    uint64_t  records, used_cells, bytes;
    uint32_t  max_cell_n;
    uint64_t  exclude[4];
    uint64_t  gen;                      /* build serial: keys the oracle caches */
    bool      ready;
    /* The final side's far end: the records by (wall, top signature), as
       global record indices, built on first use (rv_ensure). */
    uint32_t *rv_off, *rv_rec;
    size_t    rv_off_bytes, rv_rec_bytes;
    bool      rv_ready;
} RhDb;

/* The oracle of one round, evaluated lazily. lz[r][sig] holds gen<<8 | value
   (endpoint: 1 dead, 2 live; depth: 1 + reachable levels), valid only while its
   gen equals lz_gen[r]. A strip entry bumps the gen of the levels whose walls
   changed, so the others keep everything already evaluated. */
typedef struct {
    uint32_t *lz[NLV];
    uint32_t  lz_gen[NLV];
    size_t    lz_n[NLV];                /* entries allocated per level */
    uint64_t *top_live;                 /* the level above the strip: seeds */
    uint8_t  *top_reach;
    size_t    top_n;
    bool      valid;
    uint64_t  geom;
    int       wall[NLV];
    uint64_t  evals;                    /* states evaluated (diagnostics) */
} Oracle;

/* How a strip's first level is found. The database is keyed by a level's left
   colour and the signature of the level below, so the first level needs a rule
   of its own:
     START_BORDER  level 0 lies on the frame border: every legal border chain;
     START_OPEN    --rounds 4, round 1: the first level sits beside the core
                   with nothing below it, so every record matching the wall
                   colour, whatever its bottom signature;
     START_PREFIX  complete fixed levels lie below: their top signature. */
enum { START_BORDER, START_OPEN, START_PREFIX };

/* One live start of an open first level: its record (global index, which also
   orders equal keys as enumerated) and the closure key after placing it. */
typedef struct {
    uint32_t rec, sig;
    float    key;
} OpenStart;

/* Border-chain signatures of one left colour, for the corner oracle. */
typedef struct { uint32_t *sig; size_t n, cap; } SigList;

/* Everything one round's strip needs. A strip is entered many times per board
   (once per completion of the round before), and each entry recomputes these. */
typedef struct RoundState {
    int       wall[NLV];
    bool      wall_any[NLV];            /* no wall: any inner left colour (--keep_base) */
    int       start_kind;
    int       start_level;              /* first level the search places (fixed sig below it) */
    uint32_t  start_sig;                /* top colors of fixed prefix */
    int       prefix_n, suffix_n;       /* complete fixed levels near / far */
    int       top_level;                /* last DB level */
    bool      close_top;                /* closure row follows */
    bool      relaxed_hold;             /* open seam before held half */
    bool      end_fixed;                /* exact signature at far seam */
    uint32_t  end_sig;
    bool      depth_oracle;             /* final side: maximize prefix */
    bool      both;                     /* final side: also grown from its far end */
    int       far_cap;                  /* levels the far end can place, at most */
    int       wall_suffix[NLV][NUM_COLORS_TOTAL];
    int       cells_above[NLV];
    BorderChain *bc;    size_t bc_n, bc_cap;
    BorderChain *close; size_t close_n, close_cap;
    uint32_t *far_ord;  size_t far_ord_cap;     /* --no_edge: close[] by reach, highest first */
    OpenStart *os;      size_t os_n, os_cap;
    uint64_t  os_serial;                /* --trim: the search os[] was listed for */
    size_t    os_input;                 /* --trim: the input's own start, SIZE_MAX = none */
    uint32_t *seed_sig; size_t seed_n, seed_cap;   /* piece-blind closure sigs */
    uint64_t  seed_key; bool seed_valid;
    Oracle    oc;
    /* --rounds 4: an open end is live only when the next round can get past
       its corner: corner_tail indexes Rh.tail (that round, -1 = none). In a
       tail, cl[] memoises that answer per end signature (gen << 2 | 1 dead,
       2 live) and cbc[] holds its level-0 chains by left colour. */
    int       corner_tail;
    uint32_t *cl; size_t cl_n; uint32_t cl_gen; uint64_t cl_key;
    SigList   cbc[MAX_EDGE_SIDE_COLOR + 1];
} RoundState;

/* The board part of a search context, saved and restored whole. */
typedef struct {
    Oriented  grid[PUZZLE_SIDE][PUZZLE_SIDE];
    bool      has[PUZZLE_SIDE][PUZZLE_SIDE];
    uint16_t  order[PUZZLE_SIDE][PUZZLE_SIDE];
    uint64_t  placed[4], zob;
    int       avail[NUM_COLORS_TOTAL], S[NUM_COLORS_TOTAL];
    int       n_placed, rot_applied;
} BoardState;

/* --trim: one level placed by the beam. Its board is its ancestors' levels,
   replayed from the cut board (a round change turns the board). */
typedef struct {
    int32_t  parent;                    /* index into the log, -1 = the cut board */
    uint8_t  round, level;
    bool     on_input;                  /* every level so far as on the input */
    uint16_t pid[MAX_W];
    uint8_t  spin[MAX_W];
    uint32_t sig;                       /* the signature above the level */
    float    rank;                      /* closure key + noise: what the selection sorts by */
    uint32_t order;                     /* push order within its layer */
    uint64_t hash;                      /* same hash: same future (merged) */
    uint64_t bkey;                      /* round 1's colours facing round 4 */
    uint64_t wkey;                      /* walls of the first levels (the last round's end) */
} BeamNode;

typedef struct { BeamNode *v; size_t n, cap; } BeamVec;

/* --trim: a level that fits on the board being expanded, scored before it is
   placed. */
typedef struct {
    float    rank, noise;
    uint32_t j;                         /* record of its cell, border chain or open start */
    uint8_t  wall;
} BeamCand;

typedef enum { HOLD_REPORT_OFF, HOLD_REPORT_ACTIVE, HOLD_REPORT_EMPTY,
               HOLD_REPORT_FALLBACK } HoldReport;

/* Search state shared by every thread working on one board. */
typedef struct {
    omp_lock_t lock;
    Snap      *best; uint32_t best_n, best_cap;   /* a uniform sample of the ties */
    uint64_t   found;                   /* boards found at best_depth */
    bool       recount;                 /* the next board at best_depth starts the count again */
    uint64_t   rng;
    int        best_depth;
    int        best_back;               /* the most far-end pieces on a deepest board */
    uint64_t   bound;                   /* best_depth + 1, read lock-free */
    bool       truncated;
    volatile int stop;                  /* time budget hit: every worker stops */
    double     t_config;
} RhShared;

/* Per-board counters, merged into g_stats when the board ends. */
typedef struct {
    uint64_t nodes;
    uint32_t strips[NRD], done[NRD];
    double   oracle_sec;
    int      refuted_level;             /* first COLOR_DEAD / NO_CLOSURE level */
    int      refuted_round;
    const char *refuted_what;
} BoardCount;

typedef struct Rh {
    /* configuration of this board's pass */
    int       W, rounds, rotate;
    bool      hold_band;
    /* the board, in frame coordinates */
    Oriented  grid[PUZZLE_SIDE][PUZZLE_SIDE];
    bool      has[PUZZLE_SIDE][PUZZLE_SIDE];
    uint16_t  order[PUZZLE_SIDE][PUZZLE_SIDE];
    uint64_t  placed[4];
    uint64_t  base_used[4];             /* pieces kept when the search starts */
    int       rot_applied;
    int       n_placed;
    int       avail[NUM_COLORS_TOTAL];
    int       input_placed, base_kept;
    bool      base_ok;                  /* --keep_base: the base row is kept */
    char      in_id[96];
    uint32_t  line_id;
    int       clue_orient;
    /* hold */
    int       hold_kept, hold_near_occupied;
    bool      hold_active;
    bool      hold_mask[PUZZLE_SIDE][PUZZLE_SIDE];
    bool      hold_expected[NUM_PIECES];
    int       hold_expected_pos[NUM_PIECES];
    uint8_t   hold_expected_rot[NUM_PIECES];
    HoldReport hold_report;
    char      hold_reason[128];
    char      board_reason[512];
    /* search */
    Snap      input_snap;
    RoundState rd[NRD];
    RhDb     *db;
    RhDb     *own_db;                   /* this thread's database */
    RhDb     *base;                     /* the family's shared database */
    uint32_t  base_fam;
    RhShared *sh;
    RhShared  sh_own;
    BoardCount ct;
    uint64_t  nodes, nodes_flushed;
    uint32_t  tick;
    bool      stop_now;
    uint32_t  verbose_seen[NRD];
    /* --rounds 4 */
    int       S[NUM_COLORS_TOTAL];      /* free half-edges per colour: the closure key */
    bool      track_S;
    uint64_t  serial4;                  /* this search: keys the corner oracle */
    RoundState tail[2];                 /* rounds 2 and 3 from their corners (corner oracle) */
    uint32_t *ord; uint8_t *ord_reach;  /* final round: a level's records, deepest first */
    size_t    ord_cap, ord_per;
    /* the final side's far end (far_run) */
    int       far_floor, far_depth, far_best, far_lim, far_pieces;
    bool      far_measure;
    /* --keep_base with both ends: round 4 lifts the W x W block (the base and
       round 1's levels 1..W-1) and searches it again from the corner */
    bool      lift;
    int       order_shift, far_from;    /* placement numbers past a lifted block; the far end's first */
    Oriented  lift_grid[MAX_W][MAX_W];
    uint16_t  lift_order[MAX_W][MAX_W];
    /* --trim */
    uint64_t  zob;                      /* Zobrist hash of the placed set */
    BoardState cut;                     /* the board the search starts from */
    int16_t   input_at[NUM_PIECES];     /* the input's piece per cell (search space), -1 */
    bool      beam_on;
    int       beam_from;                /* pieces placed when the expansion began */
    int32_t   beam_parent;
    const BeamNode *blog;               /* the beam's log (the master's) */
    bool      beam_dropped;             /* boards were dropped: the beam was not exact */
    bool      beam_own;                 /* this beam keeps the input's own path */
    float     beam_noise;               /* scale of the noise in this beam's ranks */
    uint64_t  beam_seed;
    size_t    beam_n, beam_kids;        /* this beam's width; children per board in this layer */
    float     push_noise;               /* the noise of the child being placed */
    BeamVec   kids;                     /* children of this context's expansions */
    BeamCand *cand; size_t cand_cap;
    uint64_t *seen; size_t seen_n, seen_cap;    /* round-3 completions already searched */
    uint32_t  trim_beams, trim_best;    /* beams run; the one that found the result */
    uint64_t  trim_sides;               /* round-3 completions searched */
    int       trim_stop;                /* bare --trim: why the sampling stopped (k_trim_stop) */
    RoundState rd1_stash;               /* a worker's own round 1 while it borrows one */
    bool      rd1_own;
    /* search-parallel split of round 1 */
    bool      collecting;
    int       split_level;
    struct SplitTask *tasks; size_t task_n, task_cap;
} Rh;

typedef struct SplitTask {
    uint16_t pid[NLV][MAX_W];
    uint8_t  spin[NLV][MAX_W];
    uint32_t sig;
} SplitTask;

/* The context of the board this thread is searching. */
static __thread Rh *RH = NULL;
#define DBX (RH->db)

/* Every search stopping condition in one place. The clock is read every
   CHECK_EVERY calls; the flags it sets are sticky for the board. */
static void progress_tick(void);
static bool budget_spent(void) {
    if (RH->stop_now) return true;
    if (++RH->tick % CHECK_EVERY) return false;
    double now = omp_get_wtime();
    uint64_t d = RH->nodes - RH->nodes_flushed;
    RH->nodes_flushed = RH->nodes;
    #pragma omp atomic
    g_nodes_all += d;
    if (g_verbose && now >= g_next_progress) progress_tick();
    bool spent = g_stop || RH->sh->stop ||
        (g_max_wall_sec > 0.0 && now - g_t_start >= g_max_wall_sec) ||
        (g_config_time_sec > 0.0 && now - RH->sh->t_config >= g_config_time_sec);
    if (!spent && g_max_boards > 0) {
        uint64_t e;
        #pragma omp atomic read
        e = g_emitted;
        spent = e >= g_max_boards;
    }
    if (spent) { RH->stop_now = true; RH->sh->stop = 1; RH->sh->truncated = true; }
    return spent;
}

/* -- Small helpers --------------------------------------------------------- */

static Oriented rh_oriented(uint16_t pid, uint8_t spin) {
    const int e[4] = { g_seed_top[pid], g_seed_right[pid],
                       g_seed_bottom[pid], g_seed_left[pid] };
    Oriented o;
    o.piece_id = pid; o.rotation = spin;
    o.top    = (uint8_t)e[(0 + spin) & 3]; o.right = (uint8_t)e[(1 + spin) & 3];
    o.bottom = (uint8_t)e[(2 + spin) & 3]; o.left  = (uint8_t)e[(3 + spin) & 3];
    return o;
}

/* Frame sides of a piece in its canonical orientation: 0 = inner, 1 = edge,
   2 = corner. The shared module's copy of this is static, hence the local one. */
static int rh_zero_count(int pid) {
    return (g_seed_top[pid] == 0) + (g_seed_right[pid] == 0) +
           (g_seed_bottom[pid] == 0) + (g_seed_left[pid] == 0);
}

/* -- CW direction: left-right mirror ----------------------------------------
   Mirroring reverses traversal while preserving piece IDs:

       (r,c,spin) -> (r,15-c,(4-spin)&3)

   Seed, clues, input and output cross this boundary; the search itself remains
   unchanged in mirror space. */

/* Swap every piece's left and right colours (an involution), then rebuild the
   oriented catalog and everything derived from it. Called between passes when
   the direction changes, so nothing downstream ever mixes the two spaces. */
static void mirror_seed(void) {
    for (int i = 0; i < NUM_PIECES; i++) {
        int t = g_seed_left[i]; g_seed_left[i] = g_seed_right[i]; g_seed_right[i] = t;
    }
    g_cat_count = 0;
    for (int k = 0; k < g_num_inner; k++)
        for (uint8_t spin = 0; spin < 4; spin++)
            g_cat[g_cat_count++] = rh_oriented((uint16_t)g_inner_ids[k], spin);
}

/* Mirror one board in the canonical pos[]/rot[] layout, in place. */
static void mirror_line(int pos[NUM_PIECES], int rot[NUM_PIECES]) {
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (pos[pid] == 999) continue;
        int r = pos[pid] / PUZZLE_SIDE, c = pos[pid] % PUZZLE_SIDE;
        pos[pid] = r * PUZZLE_SIDE + (PUZZLE_SIDE - 1 - c);
        rot[pid] = (4 - rot[pid]) & 3;
    }
}

/* Side indices as in rh_oriented: 0=top 1=right 2=bottom 3=left. */
static int side_color(const Oriented *o, int side) {
    return side == 0 ? o->top : side == 1 ? o->right : side == 2 ? o->bottom : o->left;
}

/* The spin that puts color 0 on `side` (edges), or on both sides (corners). */
static bool orient_frame(uint16_t pid, int sideA, int sideB, Oriented *out) {
    for (uint8_t spin = 0; spin < 4; spin++) {
        Oriented o = rh_oriented(pid, spin);
        if (side_color(&o, sideA) != 0) continue;
        if (sideB >= 0 && side_color(&o, sideB) != 0) continue;
        *out = o; return true;
    }
    return false;
}

/* Random keys of the pieces: a placed set hashes to the XOR of its pieces'. */
static uint64_t g_zob[NUM_PIECES];
static void zob_init(void) {
    uint64_t x = 0x5EED0F1E2D3C4B5AULL;
    for (int p = 0; p < NUM_PIECES; p++) {
        x += 0x9E3779B97F4A7C15ULL;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        g_zob[p] = z ^ (z >> 31);
    }
}

/* Put a piece on / take it off the board's bookkeeping. The colour tally the
   parity prune reads is maintained here so the hot loop never rescans. */
static void take_piece(uint16_t pid) {
    used_set(RH->placed, pid);
    RH->zob ^= g_zob[pid];
    RH->n_placed++;
    int e[4] = { g_seed_top[pid], g_seed_right[pid], g_seed_bottom[pid], g_seed_left[pid] };
    for (int k = 0; k < 4; k++) if (color_is_inner(e[k])) RH->avail[e[k]]--;
}
static void drop_piece(uint16_t pid) {
    used_clear(RH->placed, pid);
    RH->zob ^= g_zob[pid];
    RH->n_placed--;
    int e[4] = { g_seed_top[pid], g_seed_right[pid], g_seed_bottom[pid], g_seed_left[pid] };
    for (int k = 0; k < 4; k++) if (color_is_inner(e[k])) RH->avail[e[k]]++;
}

/* -- Frame rotation -------------------------------------------------------- */

/* One clockwise quarter-turn of the whole board: cell (r,c) -> (15-c, r), and a
   piece's spin advances by 3 (its old left face becomes its new top face). */
static void rotate_cw(void) {
    Oriented ng[PUZZLE_SIDE][PUZZLE_SIDE];
    bool     nh[PUZZLE_SIDE][PUZZLE_SIDE];
    uint16_t no[PUZZLE_SIDE][PUZZLE_SIDE];
    memset(nh, 0, sizeof nh);
    memset(no, 0, sizeof no);
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!RH->has[r][c]) continue;
            ng[PUZZLE_SIDE-1-c][r] = rh_oriented(RH->grid[r][c].piece_id,
                                                 (uint8_t)((RH->grid[r][c].rotation + 3) & 3));
            nh[PUZZLE_SIDE-1-c][r] = true;
            no[PUZZLE_SIDE-1-c][r] = RH->order[r][c];
        }
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            if (nh[r][c]) RH->grid[r][c] = ng[r][c];
    memcpy(RH->has,  nh, sizeof RH->has);
    memcpy(RH->order, no, sizeof RH->order);
    RH->rot_applied = (RH->rot_applied + 1) & 3;
}

/* Map a frame cell back out of the turns, undoing `k` of them. One turn back is
   (R,C) -> (C, 15-R). This lands in the space the SEARCH calls the board, which
   under --cw is still mirrored -- frame_to_input below goes the last step. */
static void frame_to_orig(int R, int C, int k, int *r, int *c) {
    for (int i = 0; i < (k & 3); i++) { int nr = C, nc = PUZZLE_SIDE-1-R; R = nr; C = nc; }
    *r = R; *c = C;
}

/* The same map carried one step further, to the board the user handed in. */
static void frame_to_input(int R, int C, int k, int *r, int *c) {
    frame_to_orig(R, C, k, r, c);
    if (g_reverse) *c = PUZZLE_SIDE - 1 - *c;
}

/* -- Eternity II clue pieces ------------------------------------------------
   Every retained shape keeps the center, so --clue_center verifies it. The four
   off-center clues may be searched; record and border-chain filters pin their
   piece, cell and spin. */

/* One clockwise quarter-turn applied to a cell and a spin, matching rotate_cw
   exactly: (r,c) -> (15-c, r) and spin -> (spin+3)&3. */
static void orig_to_frame(int r, int c, int spin, int k, int *R, int *C, int *S) {
    for (int i = 0; i < (k & 3); i++) {
        int nr = PUZZLE_SIDE-1-c, nc = r;
        r = nr; c = nc; spin = (spin + 3) & 3;
    }
    *R = r; *C = c; *S = spin;
}

/* orig_to_frame must invert frame_to_orig for every cell and turn count. A wrong
   spin direction here would pin the right piece the wrong way round, so it is
   checked rather than commented. Runs once, only when a clue flag is set. */
static void check_frame_maps(void) {
    for (int k = 0; k < 4; k++)
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int c = 0; c < PUZZLE_SIDE; c++) {
                int R, C, S, br, bc;
                orig_to_frame(r, c, 0, k, &R, &C, &S);
                frame_to_orig(R, C, k, &br, &bc);
                if (br != r || bc != c)
                    fatal("orig_to_frame/frame_to_orig disagree at k=%d (%d,%d) -> (%d,%d) -> (%d,%d)",
                          k, r, c, R, C, br, bc);
            }
}

/* Is this clue entry active under the current flags? Entry 0 is the center. */
static inline bool clue_on(int k) {
    return (k == 0) ? (g_clue_mask & CLUE_CENTER) != 0 : (g_clue_mask & CLUE_CORNERS) != 0;
}

/* The clue table this pass searches against: g_clue, mirrored under --cw. The
   row index keeps its meaning -- the input board is mirrored too -- and g_clue
   itself stays untouched, so messages name cells on the user's board. */
static ClueCell g_rh_clue[4][CLUE_N];

static void init_clue_table(void) {
    memcpy(g_rh_clue, g_clue, sizeof g_rh_clue);
    if (!g_reverse) return;
    for (int o = 0; o < 4; o++)
        for (int k = 0; k < CLUE_N; k++) {
            ClueCell *cc = &g_rh_clue[o][k];
            cc->col  = (uint8_t)(PUZZLE_SIDE - 1 - cc->col);
            cc->spin = (uint8_t)((4 - cc->spin) & 3);
        }
}

/* The orientation this board committed to: the one satisfying the most enabled
   clues. -1 when it satisfies none. */
static int rh_clue_orient_of(const int pos[NUM_PIECES], const int rot[NUM_PIECES]) {
    int best = -1, best_n = 0;
    for (int o = 0; o < 4; o++) {
        int n = 0;
        for (int k = 0; k < CLUE_N; k++) {
            if (!clue_on(k)) continue;
            const ClueCell *cc = &g_rh_clue[o][k];
            if (pos[cc->piece] == cc->row * PUZZLE_SIDE + cc->col && rot[cc->piece] == cc->spin) n++;
        }
        if (n > best_n) { best = o; best_n = n; }
    }
    return best;
}

/* Is `pid` one of the enabled clue pieces? */
static inline bool rh_is_clue_piece(uint16_t pid) {
    if (!g_clue_mask || RH->clue_orient < 0) return false;
    for (int k = 0; k < CLUE_N; k++)
        if (clue_on(k) && g_rh_clue[RH->clue_orient][k].piece == pid) return true;
    return false;
}

/* The clue owed by frame cell (R,C) under the current rotation, or NULL. */
static const ClueCell *rh_clue_at_frame(int R, int C, int *spin_out) {
    if (!g_clue_mask || RH->clue_orient < 0) return NULL;
    for (int k = 0; k < CLUE_N; k++) {
        if (!clue_on(k)) continue;
        const ClueCell *cc = &g_rh_clue[RH->clue_orient][k];
        int fr, fc, fs;
        orig_to_frame(cc->row, cc->col, cc->spin, RH->rot_applied, &fr, &fc, &fs);
        if (fr == R && fc == C) { *spin_out = fs; return cc; }
    }
    return NULL;
}

/* The same map on a whole frame rectangle, for the log. */
static void box_to_orig(int R0, int R1, int C0, int C1, int k,
                        int *r0, int *r1, int *c0, int *c1) {
    int a_r, a_c, b_r, b_c;
    frame_to_input(R0, C0, k, &a_r, &a_c);
    frame_to_input(R1, C1, k, &b_r, &b_c);
    *r0 = a_r < b_r ? a_r : b_r; *r1 = a_r < b_r ? b_r : a_r;
    *c0 = a_c < b_c ? a_c : b_c; *c1 = a_c < b_c ? b_c : a_c;
}

/* -- The width-W chain database -------------------------------------------- */
/* A signature is the W-color tuple a level exposes upward: (W-1) inner + 1
 * frame-interface, so a chain's exposed tops index the next level's cell. */

/* Smallest field width (>= 1 bit) that can index n items. */
static int bits_for(int n) { int b = 1; while ((1 << b) < n) b++; return b; }

/* The chain width, with its range visible to the optimizer. */
static inline int clamp_w(int w) { return w < 2 ? 2 : w > MAX_W ? MAX_W : w; }
static inline int chain_w(void) { return clamp_w(RH->W); }

/* --no_edge: a level's terminal is this frame piece, which is never placed: it
   stands for "no piece" in every record, with interface colour 1. */
#define NO_PIECE ((uint16_t)g_edge_term[0].piece_id)
/* The pieces a level places. */
static inline int level_cells(void) { return chain_w() - o_no_edge; }
static inline bool on_frame(int r, int c) {
    return r == 0 || r == PUZZLE_SIDE-1 || c == 0 || c == PUZZLE_SIDE-1;
}

/* Pack W colors into a signature: (W-1) inner-color INDICES (0..16) and one raw
   frame-interface color (1..5). Mixed-radix, interface color innermost. */
static uint32_t sig_make_w(int W, const int inner_idx[], int b_iface) {
    uint32_t s = 0;
    for (int i = 0; i < W - 1; i++) s = s*DIM_INNER + (uint32_t)inner_idx[i];
    return s*MAX_EDGE_SIDE_COLOR + (uint32_t)(b_iface - 1);
}
static uint32_t sig_make(const int inner_idx[], int b_iface) {
    return sig_make_w(chain_w(), inner_idx, b_iface);
}

/* Inverse of sig_make, writing RAW colors: what the record codec and
   decode_inner_chain() expect as the cell's bottom colors. */
static inline void sig_bottoms_w(int W, uint32_t sig, uint8_t bot[]) {
    bot[W-1] = (uint8_t)(sig % MAX_EDGE_SIDE_COLOR + 1);
    uint32_t q = sig / MAX_EDGE_SIDE_COLOR;
    for (int i = W - 2; i >= 0; i--) { bot[i] = (uint8_t)(q % DIM_INNER + COLOR_MIN); q /= DIM_INNER; }
}

/* Record codec: (W-1) inner fields of lb_bits (each piece's index inside its
   (left,bottom) catalog bucket) plus one terminal field of term_bits (its index
   inside the per-left edge-terminal bucket). */
static inline uint32_t rh_pack(const RhDb *d, const uint8_t f[], int term) {
    const int n = clamp_w(d->W) - 1;   /* bounded, so the vectorizer stays inside f[MAX_W] */
    uint32_t w = 0;
    for (int i = 0; i < n; i++) w |= (uint32_t)f[i] << (d->lb_bits * i);
    return w | ((uint32_t)term << (d->lb_bits * n));
}
static inline void rh_unpack(const RhDb *d, uint32_t w, uint8_t f[], int *term) {
    const int n = clamp_w(d->W) - 1;
    uint32_t m = (1u << d->lb_bits) - 1u, tm = (1u << d->term_bits) - 1u;
    for (int i = 0; i < n; i++) f[i] = (uint8_t)((w >> (d->lb_bits * i)) & m);
    *term = (int)((w >> (d->lb_bits * n)) & tm);
}

/* Decode record j of a cell keyed by (la_color, bot[0..W-1]): the catalog
   indices of the inner pieces, the terminal's index into g_edge_term and, when
   succ is not NULL, the signature of the chain's exposed tops. */
static inline bool rh_decode(const RhDb *d, const Cell *cell, uint32_t j, int la_color,
                             const uint8_t bot[], uint16_t ci[], int *term,
                             uint32_t *succ) {
    const int W = clamp_w(d->W);
    uint8_t loc[MAX_W]; int t_idx;
    rh_unpack(d, rec_load(cell->rec, j, d->rec_bytes), loc, &t_idx);
    uint64_t ignored[4] = {0,0,0,0};
    if (!decode_inner_chain(loc, W - 1, la_color, bot, ci, ignored, ignored)) return false;
    int cl = g_cat[ci[W-2]].right;
    if (o_no_edge) *term = 0;
    else if (t_idx >= g_edge_term_by_left_n[cl]) return false;
    else *term = g_edge_term_by_left[cl][t_idx];
    if (succ) {
        uint32_t s = 0;
        for (int i = 0; i < W - 1; i++) s = s*DIM_INNER + (uint32_t)INNER_IDX(g_cat[ci[i]].top);
        *succ = s*MAX_EDGE_SIDE_COLOR + (uint32_t)(o_no_edge ? 0 : g_edge_term[*term].top - 1);
    }
    return true;
}

/* Grow one chain: walk (W-1) inner pieces left to right, then attach every
   legal frame-right edge terminal. `used` carries the excluded set down, so a
   record never contains an excluded piece NOR repeats a piece within itself.
   Two passes: store=false counts records per cell, store=true writes them. */
static void db_dfs(RhDb *d, int depth, int la, int next_left, int bidx[], uint8_t locs[],
                   uint64_t used[4], uint32_t *work, bool store) {
    const int W = clamp_w(d->W);
    if (depth == W - 1) {
        int cl = next_left;
        if (!color_is_inner(cl)) return;
        const int nt = o_no_edge ? 1 : g_edge_term_by_left_n[cl];
        for (int k = 0; k < nt; k++) {
            int t = o_no_edge ? 0 : g_edge_term_by_left[cl][k];
            if (used_test(used, g_edge_term[t].piece_id)) continue;
            uint64_t fi = (uint64_t)la * d->nsig + sig_make_w(W, bidx, o_no_edge ? 1 : g_edge_term[t].bottom);
            if (!store) {
                #pragma omp atomic
                work[fi]++;
            } else {
                uint32_t pos;
                #pragma omp atomic capture
                pos = work[fi]++;
                rec_store(d->cells[fi]->rec, pos, d->rec_bytes, rh_pack(d, locs, k));
            }
        }
        return;
    }
    for (int i = 0; i < g_left_count[next_left]; i++) {
        int ci = g_left_bucket[next_left][i];
        uint16_t pid = g_cat[ci].piece_id;
        if (used_test(used, pid)) continue;
        bidx[depth] = INNER_IDX(g_cat[ci].bottom);
        locs[depth] = (uint8_t)g_cat_to_lb_local[ci];
        used_set(used, pid);
        db_dfs(d, depth+1, la, g_cat[ci].right, bidx, locs, used, work, store);
        used_clear(used, pid);
    }
}

/* One full pass of the build, parallel over the first piece of the chain. */
static void db_pass(RhDb *d, uint32_t *work, bool store) {
    #pragma omp parallel for schedule(dynamic, 4)
    for (int ci0 = 0; ci0 < g_cat_count; ci0++) {
        uint16_t pid0 = g_cat[ci0].piece_id;
        if (used_test(d->exclude, pid0)) continue;
        uint64_t used[4];
        memcpy(used, d->exclude, sizeof used);
        uint8_t locs[MAX_W]; int bidx[MAX_W];
        int la = INNER_IDX(g_cat[ci0].left);
        bidx[0] = INNER_IDX(g_cat[ci0].bottom);
        locs[0] = (uint8_t)g_cat_to_lb_local[ci0];
        used_set(used, pid0);
        db_dfs(d, 1, la, g_cat[ci0].right, bidx, locs, used, work, store);
    }
}

static __thread int s_cmp_bytes;
static int cmp_chain_record(const void *a, const void *b) {
    return memcmp(a, b, (size_t)s_cmp_bytes);
}

static void db_free(RhDb *d) {
    if (d->rv_off) munmap(d->rv_off, d->rv_off_bytes);
    if (d->rv_rec) munmap(d->rv_rec, d->rv_rec_bytes);
    if (d->arena) munmap(d->arena, d->arena_bytes);
    if (d->succ)  munmap(d->succ, d->succ_bytes);
    if (d->pids)  munmap(d->pids, d->pids_bytes);
    free(d->rec_off); free(d->cells);
    memset(d, 0, sizeof *d);
}

/* Build the chain database for width W without the pieces in `exclude`. Two
   passes (count, then store) into one arena; then every record's successor
   signature and piece ids are cached. Runs on every thread of the current team
   (one thread inside a board-parallel worker). */
static void build_chain_db(RhDb *d, int W, const uint64_t exclude[4]) {
    db_free(d);
    d->W = W;
    d->nsig = MAX_EDGE_SIDE_COLOR;
    for (int i = 0; i < W - 1; i++) d->nsig *= DIM_INNER;
    d->ncell = (uint64_t)DIM_INNER * d->nsig;
    memcpy(d->exclude, exclude, sizeof d->exclude);
    d->cells = calloc(d->ncell, sizeof(Cell *));
    if (!d->cells) fatal("calloc for %" PRIu64 " chain cells failed", d->ncell);

    int maxt = 1;
    for (int c = 0; c < NUM_COLORS_TOTAL && !o_no_edge; c++)
        if (g_edge_term_by_left_n[c] > maxt) maxt = g_edge_term_by_left_n[c];
    d->lb_bits = g_lb_bits; d->term_bits = bits_for(maxt);
    if ((W - 1) * d->lb_bits + d->term_bits > 32)
        fatal("chain record needs %d bits (>32)", (W-1)*d->lb_bits + d->term_bits);
    d->rec_bytes = ((W - 1) * d->lb_bits + d->term_bits + 7) / 8;

    uint32_t *cnt = calloc(d->ncell, sizeof(uint32_t));
    if (!cnt) fatal("calloc for chain count array (%" PRIu64 " cells) failed", d->ncell);
    db_pass(d, cnt, false);

    uint64_t bytes = 0, cells = 0; d->records = 0; d->max_cell_n = 0;
    for (uint64_t fi = 0; fi < d->ncell; fi++) {
        if (!cnt[fi]) continue;
        bytes += cell_stride(cnt[fi], d->rec_bytes);
        d->records += cnt[fi]; cells++;
        if (cnt[fi] > d->max_cell_n) d->max_cell_n = cnt[fi];
    }
    if (!cells) fatal("chain database is empty: no legal width-%d chain from this pool", W);
    if (d->records > UINT32_MAX) fatal("too many chain records (%" PRIu64 ")", d->records);
    d->arena = arena_map(bytes); d->arena_bytes = bytes;
    d->rec_off = xmalloc(((size_t)d->ncell + 1u) * sizeof(uint32_t));
    uint64_t off = 0, roff = 0;
    for (uint64_t fi = 0; fi < d->ncell; fi++) {
        d->rec_off[fi] = (uint32_t)roff;
        roff += cnt[fi];
        if (!cnt[fi]) continue;
        Cell *c = (Cell *)(d->arena + off);
        c->n = cnt[fi]; c->_pad = 0;
        d->cells[fi] = c;
        off += cell_stride(cnt[fi], d->rec_bytes);
    }
    d->rec_off[d->ncell] = (uint32_t)roff;
    memset(cnt, 0, d->ncell * sizeof(uint32_t));
    db_pass(d, cnt, true);
    free(cnt);

    /* Parallel insertion uses atomic slots; sorting each cell fixes the order. */
    const int rb = d->rec_bytes;
    #pragma omp parallel
    {
        s_cmp_bytes = rb;
        #pragma omp for schedule(dynamic, 512)
        for (long long ffi = 0; ffi < (long long)d->ncell; ffi++) {
            Cell *cell = d->cells[(uint64_t)ffi];
            if (cell && cell->n > 1)
                qsort(cell->rec, cell->n, (size_t)rb, cmp_chain_record);
        }
    }

    /* The record caches: successor signature (UINT32_MAX when the record does
       not decode) and the W piece ids, terminal last. */
    d->succ_bytes = (size_t)d->records * sizeof(uint32_t);
    d->succ = arena_map(d->succ_bytes);
    d->pids_bytes = (size_t)d->records * (size_t)W;
    d->pids = arena_map(d->pids_bytes);
    #pragma omp parallel for schedule(dynamic, 256)
    for (long long ffi = 0; ffi < (long long)d->ncell; ffi++) {
        uint64_t fi = (uint64_t)ffi;
        const Cell *cell = d->cells[fi];
        if (!cell) continue;
        int wall = (int)(fi / d->nsig) + COLOR_MIN;
        uint8_t bot[MAX_W]; sig_bottoms_w(W, (uint32_t)(fi % d->nsig), bot);
        uint32_t base = d->rec_off[fi];
        for (uint32_t j = 0; j < cell->n; j++) {
            uint16_t ci[MAX_W] = {0}; int term = 0; uint32_t succ = 0;
            uint8_t *p = d->pids + (size_t)(base + j) * (size_t)W;
            if (rh_decode(d, cell, j, wall, bot, ci, &term, &succ)) {
                d->succ[base+j] = succ;
                for (int i = 0; i < W - 1; i++) p[i] = (uint8_t)g_cat[ci[i]].piece_id;
                p[W-1] = (uint8_t)g_edge_term[term].piece_id;
            } else {
                d->succ[base+j] = UINT32_MAX;
                memset(p, 0, (size_t)W);
            }
        }
    }
    d->used_cells = cells;
    d->bytes = bytes;
    #pragma omp atomic capture
    d->gen = ++g_board_serial_seq;
    d->ready = true;
}

/* A database for a larger excluded set, taken from one already built: the
 * records of `b` whose pieces are all outside `ex`, in the same order. Every
 * record caches its piece ids, so this is one sequential pass with no
 * enumeration, sort or decode, and the result equals build_chain_db(d, b->W,
 * ex) whenever b->exclude is a subset of ex. Records that do not decode are
 * kept, as a build keeps them; every reader skips them. The buffers stay
 * mapped from one call to the next, sized for `b`: fresh pages would cost
 * more than the copy. */
static inline void copy_small(uint8_t *dst, const uint8_t *src, int n) {
    switch (n) {
        case 1: dst[0] = src[0]; break;
        case 2: memcpy(dst, src, 2); break;
        case 3: memcpy(dst, src, 3); break;
        case 4: memcpy(dst, src, 4); break;
        case 5: memcpy(dst, src, 5); break;
        default: memcpy(dst, src, (size_t)n); break;
    }
}

static void derive_chain_db(RhDb *d, const RhDb *b, const uint64_t ex[4]) {
    const int W = b->W, rb = b->rec_bytes;
    if (!d->cells || d->ncell != b->ncell || d->W != W) {
        db_free(d);
        d->cells = xmalloc(b->ncell * sizeof(Cell *));
        d->rec_off = xmalloc(((size_t)b->ncell + 1u) * sizeof(uint32_t));
    }
    if (b->bytes > d->arena_bytes) {
        if (d->arena) munmap(d->arena, d->arena_bytes);
        d->arena = arena_map(b->bytes); d->arena_bytes = b->bytes;
    }
    if (b->records * sizeof(uint32_t) > d->succ_bytes) {
        if (d->succ) munmap(d->succ, d->succ_bytes);
        d->succ_bytes = b->records * sizeof(uint32_t); d->succ = arena_map(d->succ_bytes);
    }
    if (b->records * (uint64_t)W > d->pids_bytes) {
        if (d->pids) munmap(d->pids, d->pids_bytes);
        d->pids_bytes = b->records * (uint64_t)W; d->pids = arena_map(d->pids_bytes);
    }
    d->W = W; d->nsig = b->nsig; d->ncell = b->ncell;
    d->rv_ready = false;
    d->lb_bits = b->lb_bits; d->term_bits = b->term_bits; d->rec_bytes = rb;
    memcpy(d->exclude, ex, sizeof d->exclude);
    uint8_t out[NUM_PIECES];
    for (int p = 0; p < NUM_PIECES; p++) out[p] = used_test(ex, (uint16_t)p) ? 1 : 0;

    uint64_t off = 0, cells = 0; uint32_t r = 0; d->max_cell_n = 0;
    for (uint64_t fi = 0; fi < d->ncell; fi++) {
        d->rec_off[fi] = r;
        d->cells[fi] = NULL;
        const Cell *c = b->cells[fi];
        if (!c) continue;
        Cell *dc = (Cell *)(d->arena + off);
        const uint32_t r0 = b->rec_off[fi];
        const uint32_t *bs = b->succ + r0;
        const uint8_t *bp = b->pids + (size_t)r0 * (size_t)W;
        uint32_t n = 0;
        for (uint32_t j = 0; j < c->n; j++) {
            const uint8_t *p = bp + (size_t)j * (size_t)W;
            if (bs[j] != UINT32_MAX) {
                uint8_t x = 0;
                for (int i = 0; i < W; i++) x |= out[p[i]];
                if (x) continue;
            }
            copy_small(dc->rec + (size_t)n * (size_t)rb, c->rec + (size_t)j * (size_t)rb, rb);
            d->succ[r + n] = bs[j];
            copy_small(d->pids + (size_t)(r + n) * (size_t)W, p, W);
            n++;
        }
        if (!n) continue;
        dc->n = n; dc->_pad = 0;
        d->cells[fi] = dc;
        off += cell_stride(n, rb);
        r += n; cells++;
        if (n > d->max_cell_n) d->max_cell_n = n;
    }
    d->rec_off[d->ncell] = r;
    if (!cells) fatal("chain database is empty: no legal width-%d chain from this pool", W);
    d->records = r;
    d->used_cells = cells;
    d->bytes = off;
    #pragma omp atomic capture
    d->gen = ++g_board_serial_seq;
    d->ready = true;
}

/* -- Border chains (level 0 and the top closure) --------------------------- */
/* W pieces along a horizontal frame row: (W-1) edges with their frame side out,
 * then one corner in the last column with two frame sides. They chain on
 * frame-interface colors, starting from the color the placed cell at
 * (row, 15-W) exposes to its right. */

/* Frame pieces and their spins with the frame down (fs 2) or up (fs 0), plus on
   the right for corners: rebuilt by bc_tables() whenever the seed space changes. */
static uint16_t g_bc_edge[64], g_bc_corner[4];
static int      g_bc_n_edge = 0, g_bc_n_corner = 0;
static Oriented g_bc_or[NUM_PIECES][3];
static bool     g_bc_ok[NUM_PIECES][3];

static void bc_tables(void) {
    g_bc_n_edge = g_bc_n_corner = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        int z = rh_zero_count(pid);
        if (z == 1 && g_bc_n_edge < 64) g_bc_edge[g_bc_n_edge++] = (uint16_t)pid;
        if (z == 2 && g_bc_n_corner < 4) g_bc_corner[g_bc_n_corner++] = (uint16_t)pid;
        for (int fs = 0; fs <= 2; fs += 2)
            g_bc_ok[pid][fs] = (z == 1 || z == 2) &&
                orient_frame((uint16_t)pid, fs, z == 2 ? 1 : -1, &g_bc_or[pid][fs]);
    }
}

static void bc_push(BorderChain **arr, size_t *n, size_t *cap, const BorderChain *b) {
    if (*n == *cap) { *cap = *cap ? *cap*2 : 256; *arr = xrealloc(*arr, *cap * sizeof(BorderChain)); }
    (*arr)[(*n)++] = *b;
}

/* frame_side: 2 for the bottom row (frame points down), 0 for the top row. The
   corner also carries frame on its right (column 15). */
static void bc_dfs(int depth, int left_need, int frame_side, int pin_corner,
                   uint64_t used[4], BorderChain *cur, int inner[],
                   BorderChain **out, size_t *n, size_t *cap) {
    const int W = chain_w();
    if (depth == W - 1) {
        for (int k = 0; k < g_bc_n_corner; k++) {
            const int pid = g_bc_corner[k];
            if (pin_corner >= 0 && pid != pin_corner) continue;
            if (used_test(used, (uint16_t)pid)) continue;
            if (!g_bc_ok[pid][frame_side]) continue;
            const Oriented o = g_bc_or[pid][frame_side];
            if (o.left != left_need) continue;
            int expose = (frame_side == 2) ? o.top : o.bottom;
            if (!color_is_edge_iface(expose)) continue;
            cur->pid[depth] = (uint16_t)pid; cur->spin[depth] = o.rotation;
            cur->sig = sig_make(inner, expose);
            bc_push(out, n, cap, cur);
        }
        return;
    }
    for (int k = 0; k < g_bc_n_edge; k++) {
        const int pid = g_bc_edge[k];
        if (used_test(used, (uint16_t)pid)) continue;
        if (!g_bc_ok[pid][frame_side]) continue;
        const Oriented o = g_bc_or[pid][frame_side];
        if (o.left != left_need) continue;
        int expose = (frame_side == 2) ? o.top : o.bottom;
        if (!color_is_inner(expose)) continue;
        cur->pid[depth] = (uint16_t)pid; cur->spin[depth] = o.rotation;
        inner[depth] = INNER_IDX(expose);
        used_set(used, (uint16_t)pid);
        bc_dfs(depth+1, o.right, frame_side, pin_corner, used, cur, inner, out, n, cap);
        used_clear(used, (uint16_t)pid);
    }
}

/* Which corner role of the INPUT board sits at frame cell (R,15)? */
static int corner_role_at(int R) {
    int r, c;
    frame_to_input(R, PUZZLE_SIDE-1, RH->rot_applied, &r, &c);
    return (r == 0 ? 0 : 2) + (c == 0 ? 0 : 1);
}

/* --no_edge: a strip's first or closing row is any chain of W-1 inner pieces
   that fits the wall. */
static void inner_row_dfs(int depth, int left_need, int frame_side, uint64_t used[4], BorderChain *cur,
                          int inner[], BorderChain **out, size_t *n, size_t *cap) {
    const int W = chain_w();
    if (depth == W - 1) {
        cur->sig = sig_make(inner, 1);
        bc_push(out, n, cap, cur);
        return;
    }
    for (int i = 0; i < g_left_count[left_need]; i++) {
        const Oriented *o = &g_cat[g_left_bucket[left_need][i]];
        if (used_test(used, o->piece_id)) continue;
        cur->pid[depth] = o->piece_id; cur->spin[depth] = o->rotation;
        inner[depth] = INNER_IDX(frame_side == 2 ? o->top : o->bottom);
        used_set(used, o->piece_id);
        inner_row_dfs(depth + 1, o->right, frame_side, used, cur, inner, out, n, cap);
        used_clear(used, o->piece_id);
    }
}

/* All legal border chains for one horizontal frame row of the strip, starting
   from the color the placed wall cell exposes to its right, avoiding the pieces
   in `used_in`. frame_side is 2 for the strip's bottom row and 0 for its top. */
static void enumerate_border_row(int row, int frame_side, const uint64_t used_in[4],
                                 BorderChain **out, size_t *n, size_t *cap) {
    *n = 0;
    int left_need = RH->grid[row][PUZZLE_SIDE-1-RH->W].right;
    uint64_t used[4]; memcpy(used, used_in, sizeof used);
    if (o_no_edge) {
        BorderChain cur; memset(&cur, 0, sizeof cur);
        int inner[MAX_W];
        cur.pid[chain_w()-1] = NO_PIECE;
        for (int k = 0; k < CLUE_N; k++)        /* no clue cell lies on these rows */
            if (rh_is_clue_piece(g_rh_clue[0][k].piece)) used_set(used, g_rh_clue[0][k].piece);
        if (color_is_inner(left_need)) inner_row_dfs(0, left_need, frame_side, used, &cur, inner, out, n, cap);
        return;
    }
    if (!color_is_edge_iface(left_need)) return;
    int role = corner_role_at(row);
    int pin_corner = g_pin_corner[role];
    int fixed_spin = -1;
    if (RH->has[row][PUZZLE_SIDE-1]) {
        const Oriented *fixed = &RH->grid[row][PUZZLE_SIDE-1];
        if (pin_corner >= 0 && pin_corner != fixed->piece_id) return;
        pin_corner = fixed->piece_id;
        fixed_spin = fixed->rotation;
        used_clear(used, fixed->piece_id);
    }
    BorderChain cur; memset(&cur, 0, sizeof cur);
    int inner[MAX_W];
    bc_dfs(0, left_need, frame_side, pin_corner, used, &cur, inner, out, n, cap);
    if (fixed_spin >= 0) {
        size_t keep = 0;
        for (size_t i = 0; i < *n; i++)
            if ((*out)[i].spin[chain_w()-1] == (uint8_t)fixed_spin)
                (*out)[keep++] = (*out)[i];
        *n = keep;
    }
}

/* Closure chains are sorted by signature so try_close() can binary-search them. */
static int cmp_bc_sig(const void *a, const void *b) {
    uint32_t x = ((const BorderChain *)a)->sig, y = ((const BorderChain *)b)->sig;
    return (x > y) - (x < y);
}

static int cmp_bc_reach(const void *a, const void *b) {
    const BorderChain *x = a, *y = b;
    if (x->reach != y->reach) return (x->reach < y->reach) ? 1 : -1;
    return cmp_bc_sig(a, b);
}

/* -- The oracle ------------------------------------------------------------ */
/* Backward color reachability over the strip's layered graph, nodes
 * (level, signature) and arcs database records. Piece identities are ignored
 * here and enforced by the DFS, so a dead state is safe to prune. Endpoint mode
 * asks whether a state can still reach the strip's end; depth mode, for an
 * unrestricted final side, how many more whole levels it can reach when pieces
 * may repeat. States are evaluated on demand, depth first, and memoised: the
 * search touches a small part of the graph, so this beats a full backward sweep
 * per strip entry by a wide margin at W = 5. Workers of a split board share
 * round 1's tables; their writes are relaxed atomics of identical values. */

static inline uint32_t lz_get(const uint32_t *t, uint32_t sig) {
    return __atomic_load_n(&t[sig], __ATOMIC_RELAXED);
}
static inline void lz_put(uint32_t *t, uint32_t sig, uint32_t v) {
    __atomic_store_n(&t[sig], v, __ATOMIC_RELAXED);
}

static bool corner_live(int ti, uint32_t s);

/* The walls a level is tried against: its wall colour, or every inner colour
   on a level with no wall (--keep_base). */
static inline void wall_range(const RoundState *rd, int r, int *w0, int *w1) {
    if (rd->wall_any[r]) { *w0 = COLOR_MIN; *w1 = COLOR_MAX; }
    else *w0 = *w1 = rd->wall[r];
}

static bool lz_live(RoundState *rd, int r, uint32_t sig) {
    if (r > rd->top_level) {
        if (rd->corner_tail >= 0) return corner_live(rd->corner_tail, sig);
        return (rd->oc.top_live[sig >> 6] >> (sig & 63)) & 1u;
    }
    uint32_t *t = rd->oc.lz[r];
    const uint32_t g = rd->oc.lz_gen[r];
    uint32_t x = lz_get(t, sig);
    if ((x >> 8) == g) return (x & 0xFF) == 2;
    const RhDb *d = RH->db;
    bool live = false;
    int w0, w1; wall_range(rd, r, &w0, &w1);
    for (int wall = w0; wall <= w1 && !live; wall++) {
        if (!color_is_inner(wall)) continue;
        const uint64_t fi = (uint64_t)INNER_IDX(wall) * d->nsig + sig;
        const Cell *cell = d->cells[fi];
        if (!cell) continue;
        const uint32_t *sc = d->succ + d->rec_off[fi];
        for (uint32_t j = 0; j < cell->n && !live; j++) {
            const uint32_t succ = sc[j];
            if (succ == UINT32_MAX) continue;
            live = lz_live(rd, r + 1, succ);
        }
    }
    rd->oc.evals++;
    lz_put(t, sig, g << 8 | (live ? 2u : 1u));
    return live;
}

/* Further whole levels reachable from (r, sig); a top closure counts as one. */
static int lz_reach(RoundState *rd, int r, uint32_t sig) {
    if (r > rd->top_level) return rd->oc.top_reach[sig];
    uint32_t *t = rd->oc.lz[r];
    const uint32_t g = rd->oc.lz_gen[r];
    uint32_t x = lz_get(t, sig);
    if ((x >> 8) == g) return (int)(x & 0xFF) - 1;
    const RhDb *d = RH->db;
    int best = 0;
    const int cap = rd->top_level - r + 1 + (rd->close_top ? 1 : 0);
    const bool end_check = (r == rd->top_level && rd->end_fixed);
    int w0, w1; wall_range(rd, r, &w0, &w1);
    for (int wall = w0; wall <= w1 && best < cap; wall++) {
        if (!color_is_inner(wall)) continue;
        const uint64_t fi = (uint64_t)INNER_IDX(wall) * d->nsig + sig;
        const Cell *cell = d->cells[fi];
        if (!cell) continue;
        const uint32_t *sc = d->succ + d->rec_off[fi];
        for (uint32_t j = 0; j < cell->n && best < cap; j++) {
            const uint32_t succ = sc[j];
            if (succ == UINT32_MAX) continue;
            if (end_check && succ != rd->end_sig) continue;
            int cand = 1 + lz_reach(rd, r + 1, succ);
            if (cand > best) best = cand;
        }
    }
    rd->oc.evals++;
    lz_put(t, sig, g << 8 | (uint32_t)(best + 1));
    return best;
}

static void lz_bump(Oracle *oc, int r, size_t nsig) {
    if (oc->lz_n[r] < nsig) {
        free(oc->lz[r]);
        oc->lz[r] = calloc(nsig, sizeof(uint32_t));
        if (!oc->lz[r]) fatal("out of memory (oracle table)");
        oc->lz_n[r] = nsig;
        oc->lz_gen[r] = 0;
    }
    if (++oc->lz_gen[r] >= 0xFFFFFFu) {
        memset(oc->lz[r], 0, oc->lz_n[r] * sizeof(uint32_t));
        oc->lz_gen[r] = 1;
    }
}

/* Seed the table above the last database level: the closure signatures, the
   exact far seam, or "anything goes" when the strip stops below the border. */
static void oracle_alloc_top(Oracle *oc, size_t nsig) {
    if (oc->top_n >= nsig) return;
    free(oc->top_live); free(oc->top_reach);
    oc->top_live = xmalloc((nsig + 63) / 64 * sizeof(uint64_t));
    oc->top_reach = xmalloc(nsig);
    oc->top_n = nsig;
}

static void oracle_seed_top(int round) {
    RoundState *rd = &RH->rd[round];
    Oracle *oc = &rd->oc;
    const size_t nsig = DBX->nsig, nw = (nsig + 63) / 64;
    oracle_alloc_top(oc, nsig);
    if (rd->depth_oracle) {
        memset(oc->top_reach, o_no_edge && rd->close_top, nsig);     /* --no_edge: any colours close */
        if (rd->close_top)
            for (size_t i = 0; i < rd->seed_n; i++) oc->top_reach[rd->seed_sig[i]] = 1;
        return;
    }
    uint64_t *live = oc->top_live;
    if (rd->end_fixed) {
        memset(live, 0, nw * sizeof(uint64_t));
        live[rd->end_sig >> 6] |= 1ULL << (rd->end_sig & 63);
    } else if (!rd->close_top || o_no_edge) {
        for (size_t i = 0; i < nw; i++) live[i] = ~0ULL;
    } else {
        memset(live, 0, nw * sizeof(uint64_t));
        for (size_t i = 0; i < rd->seed_n; i++)
            live[rd->seed_sig[i] >> 6] |= 1ULL << (rd->seed_sig[i] & 63);
    }
}

static inline uint64_t mix64(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdULL;
}

/* Ready the round's oracle for this strip entry. A level's values depend only
   on the walls at and above it (and on what the geometry hash covers), so only
   the levels up to the highest changed wall are invalidated. */
static void oracle_prepare(int round, uint64_t board_serial) {
    RoundState *rd = &RH->rd[round];
    Oracle *oc = &rd->oc;
    const int lo = rd->start_level, hi = rd->top_level;
    uint64_t geom = mix64(board_serial, (uint64_t)lo);
    geom = mix64(geom, (uint64_t)hi);
    geom = mix64(geom, (uint64_t)rd->depth_oracle | (uint64_t)rd->close_top << 1 |
                       (uint64_t)rd->end_fixed << 2);
    geom = mix64(geom, rd->end_fixed ? rd->end_sig : 0);
    geom = mix64(geom, rd->seed_key);
    /* an end seeded by the next round's corner depends on this search's core */
    geom = mix64(geom, rd->corner_tail >= 0 ? RH->serial4 * 4 + (uint64_t)rd->corner_tail : 0);
    for (int r = lo; r <= hi; r++) geom = mix64(geom, rd->wall_any[r]);
    int h;
    if (!oc->valid || oc->geom != geom) {
        oracle_seed_top(round);
        h = hi;
    } else {
        h = -1;
        for (int r = hi; r >= lo; r--) if (rd->wall[r] != oc->wall[r]) { h = r; break; }
    }
    for (int r = lo; r <= h; r++) lz_bump(oc, r, DBX->nsig);
    memcpy(oc->wall, rd->wall, sizeof oc->wall);
    oc->geom = geom; oc->valid = true;
}

/* The piece-blind closure signatures that seed the oracle: chains avoiding only
   the pieces kept when the search started, so every entry of this round shares
   them. try_close() still uses the exact list. */
static void oracle_seed_closure(int round) {
    RoundState *rd = &RH->rd[round];
    if (o_no_edge) { rd->seed_n = 0; rd->seed_key = 0; rd->seed_valid = false; return; }
    const int row = PUZZLE_SIDE - 1;
    const Oriented *wc = &RH->grid[row][PUZZLE_SIDE-1-RH->W];
    uint64_t key = mix64(0xC105EULL, (uint64_t)wc->right);
    if (RH->has[row][PUZZLE_SIDE-1])
        key = mix64(key, (uint64_t)RH->grid[row][PUZZLE_SIDE-1].piece_id << 2 |
                         RH->grid[row][PUZZLE_SIDE-1].rotation);
    key = mix64(key, (uint64_t)RH->rot_applied);
    key = mix64(key, RH->db->gen);
    for (int k = 0; k < 4; k++) key = mix64(key, RH->base_used[k]);
    if (rd->seed_valid && rd->seed_key == key) return;
    BorderChain *tmp = NULL; size_t n = 0, cap = 0;
    enumerate_border_row(row, 0, RH->base_used, &tmp, &n, &cap);
    if (rd->seed_cap < n) { rd->seed_cap = n; rd->seed_sig = xrealloc(rd->seed_sig, n * sizeof(uint32_t)); }
    for (size_t i = 0; i < n; i++) rd->seed_sig[i] = tmp[i].sig;
    rd->seed_n = n;
    free(tmp);
    rd->seed_key = key; rd->seed_valid = true;
}

/* -- The corner oracle (--rounds 4) --------------------------------------- */
/* Rounds 1 and 2 end open, but the next round starts at a corner: a border
 * chain on its level 0, then W-1 levels walled by this round's last level, then
 * the core. An end signature s is live only when, ignoring which pieces are
 * used, some chain and records through those levels reach a live state above
 * them. That is a "tail": the next round's oracle with s's colours as the walls
 * of levels 1..W-1 (its inner tops reversed; its terminal top is the chain's
 * left colour). The core walls above are fixed for the search, so only the
 * W-1 changed levels are re-evaluated per s, and each answer is memoised. Round
 * 2's tail is seeded by round 3's the same way; round 3's end is open, since
 * round 4 is the final side. Each thread has its own tails. */

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Build both tails for this search, in round 1's frame. */
static void tails_prepare(void) {
    Rh *rh = RH;
    const int W = chain_w(), hi = PUZZLE_SIDE - 1 - W;
    #pragma omp atomic capture
    rh->serial4 = ++g_board_serial_seq;
    if (o_no_edge) return;              /* no corner to turn: the ends of rounds 1 and 2 are free */
    for (int t = 0; t < 2; t++) {
        RoundState *x = &rh->tail[t];
        memset(x->wall, 0, sizeof x->wall);
        memset(x->wall_any, 0, sizeof x->wall_any);
        x->start_kind = START_BORDER; x->start_level = 1; x->top_level = hi;
        x->close_top = x->end_fixed = x->depth_oracle = x->relaxed_hold = false;
        x->corner_tail = t == 0 ? 1 : -1;
        /* round 2 runs along the core's top row, round 3 down its left column */
        for (int L = W; L <= hi; L++)
            x->wall[L] = t == 0 ? rh->grid[hi][PUZZLE_SIDE-1-L].top : rh->grid[PUZZLE_SIDE-1-L][W].left;
        int ir, ic; frame_to_input(0, PUZZLE_SIDE-1, rh->rot_applied + t + 1, &ir, &ic);
        const int pin = g_pin_corner[(ir == 0 ? 0 : 2) + (ic == 0 ? 0 : 1)];
        for (int lc = 1; lc <= MAX_EDGE_SIDE_COLOR; lc++) {
            BorderChain *tmp = NULL, cur; size_t n = 0, cap = 0;
            memset(&cur, 0, sizeof cur);
            uint64_t used[4]; memcpy(used, rh->base_used, sizeof used);
            int inner[MAX_W];
            bc_dfs(0, lc, 2, pin, used, &cur, inner, &tmp, &n, &cap);
            SigList *L = &x->cbc[lc];
            if (L->cap < n) { L->cap = n; L->sig = xrealloc(L->sig, n * sizeof(uint32_t)); }
            L->n = 0;
            for (size_t i = 0; i < n; i++) L->sig[L->n++] = tmp[i].sig;
            free(tmp);
            qsort(L->sig, L->n, sizeof(uint32_t), cmp_u32);   /* each start state once */
            size_t u = 0;
            for (size_t i = 0; i < L->n; i++) if (!u || L->sig[u-1] != L->sig[i]) L->sig[u++] = L->sig[i];
            L->n = u;
        }
    }
}

/* Can the round of tail ti get past its corner when the round before ends on s? */
static bool corner_live(int ti, uint32_t s) {
    Rh *rh = RH;
    RoundState *t = &rh->tail[ti];
    Oracle *oc = &t->oc;
    const size_t nsig = rh->db->nsig;
    const int W = chain_w();
    if (t->cl_key != rh->serial4 || t->cl_n < nsig) {
        if (t->cl_n < nsig) {
            free(t->cl);
            t->cl = calloc(nsig, sizeof(uint32_t));
            if (!t->cl) fatal("out of memory (corner oracle)");
            t->cl_n = nsig; t->cl_gen = 0;
        }
        if (++t->cl_gen >= (1u << 29)) { memset(t->cl, 0, t->cl_n * sizeof(uint32_t)); t->cl_gen = 1; }
        t->cl_key = rh->serial4;
        oc->valid = false;
    }
    const uint32_t x = t->cl[s];
    if ((x >> 2) == t->cl_gen) return (x & 3) == 2;
    uint8_t top[MAX_W]; sig_bottoms_w(W, s, top);
    for (int k = 1; k < W; k++) t->wall[k] = top[W-1-k];
    int h = 0;
    if (!oc->valid) {
        oracle_alloc_top(oc, nsig);
        for (size_t i = 0; i < (nsig + 63) / 64; i++) oc->top_live[i] = ~0ULL;
        h = t->top_level;
    } else {
        for (int r = W - 1; r >= 1 && !h; r--) if (t->wall[r] != oc->wall[r]) h = r;
    }
    for (int r = 1; r <= h; r++) lz_bump(oc, r, nsig);
    memcpy(oc->wall, t->wall, sizeof oc->wall);
    oc->valid = true;
    bool live = false;
    const SigList *L = &t->cbc[top[W-1]];
    for (size_t i = 0; i < L->n && !live; i++) live = lz_live(t, 1, L->sig[i]);
    t->cl[s] = t->cl_gen << 2 | (live ? 2u : 1u);
    return live;
}

/* -- Parity / supply prune ------------------------------------------------- */
/* Exact whenever the strip is the last unfilled region: then every side of every
 * unplaced piece either faces a known boundary or pairs with another unplaced
 * piece inside the strip. So for every inner color the surplus must be
 * non-negative, and even. */

static void parity_prepare(int round) {
    RoundState *rd = &RH->rd[round];
    memset(rd->wall_suffix, 0, sizeof rd->wall_suffix);
    for (int r = rd->top_level; r >= 0; r--) {
        memcpy(rd->wall_suffix[r], rd->wall_suffix[r+1], sizeof rd->wall_suffix[r]);
        if (color_is_inner(rd->wall[r])) rd->wall_suffix[r][rd->wall[r]]++;
    }
    for (int r = 0; r <= MAX_LEVEL+1; r++) {
        int lv = rd->top_level - r + 1; if (lv < 0) lv = 0;
        rd->cells_above[r] = lv * chain_w() + (rd->close_top ? chain_w() : 0);
    }
}

/* Sound only when the strip is the last unfilled region. */
static bool parity_ok(int round, int level, uint32_t sig) {
    const RoundState *rd = &RH->rd[round];
    if (rd->depth_oracle || rd->relaxed_hold || RH->rounds == 4 || o_no_edge) return true;
    if (rd->cells_above[level] != NUM_PIECES - RH->n_placed) return true;
    if (!rd->cells_above[level]) return true;
    const int W = chain_w();
    uint8_t bot[MAX_W]; sig_bottoms_w(W, sig, bot);
    int need[NUM_COLORS_TOTAL] = {0};
    for (int i = 0; i < W - 1; i++) need[bot[i]]++;
    for (int c = COLOR_MIN; c <= COLOR_MAX; c++) {
        int s = RH->avail[c] - need[c] - rd->wall_suffix[level][c];
        if (s < 0 || (s & 1)) return false;
    }
    return true;
}

/* -- The furthest it got --------------------------------------------------- */
/* Depth is PIECES ON THE BOARD -- the one measure comparable across rounds.
 * Boards are kept in the search's orientation with the frame turns undone (the
 * board as handed in, mirrored under --cw). */

/* Snapshot with the frame turns undone. order[] is zero for retained pieces and
   otherwise records when the piece entered the current DFS path. */
static void snapshot(Snap *s) {
    for (int i = 0; i < NUM_PIECES; i++) { s->pos[i] = 999; s->rot[i] = 0; s->order[i] = 0; }
    s->placed = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!RH->has[r][c]) continue;
            int ar, ac; frame_to_orig(r, c, RH->rot_applied, &ar, &ac);
            uint16_t pid = RH->grid[r][c].piece_id;
            s->pos[pid] = ar*PUZZLE_SIDE + ac;
            s->rot[pid] = (RH->grid[r][c].rotation + RH->rot_applied) & 3;
            s->order[pid] = RH->order[r][c];
            s->placed++;
        }
    s->far_from = RH->far_pieces ? RH->far_from : 0;
}

/* The newest placement of a board: ties are compared behind it. */
static int snap_newest(const Snap *s) {
    int n = 0;
    for (int p = 0; p < NUM_PIECES; p++) if (s->order[p] > n) n = s->order[p];
    return n;
}

/* Is a piece placed `o`-th behind the frontier: not among the last --tie_depth
   chain levels placed, nor, with a far end, among the last levels placed from
   the start (the levels on both sides of the gap)? */
static inline bool behind_frontier(const Snap *s, int o, int newest, long sep) {
    if (o > newest - sep) return false;
    if (s->far_from && o < s->far_from && o >= s->far_from - sep) return false;
    return true;
}

/* Two ties are apart when they differ somewhere behind the frontier of either:
   variants of the levels last placed are not. */
static bool ties_apart(const Snap *a, int newest_a, const Snap *b, int newest_b) {
    long sep = (long)g_tie_depth * level_cells();
    for (int p = 0; p < NUM_PIECES; p++) {
        if (a->pos[p] == b->pos[p] && a->rot[p] == b->rot[p]) continue;
        if ((a->pos[p] != 999 && behind_frontier(a, a->order[p], newest_a, sep)) ||
            (b->pos[p] != 999 && behind_frontier(b, b->order[p], newest_b, sep))) return true;
    }
    return false;
}

/* Pieces placed differently (cell or spin): the diversity distance. */
static int snap_distance(const Snap *a, const Snap *b) {
    int d = 0;
    for (int p = 0; p < NUM_PIECES; p++) d += a->pos[p] != b->pos[p] || a->rot[p] != b->rot[p];
    return d;
}

/* Can a board of `depth` pieces still change the result? Only when it reaches
   the deepest found: every tie there is counted. Read without the lock: a
   stale bound is an older, lower one, which only prunes less. */
static inline bool cannot_help(int depth) {
    uint64_t b;
    #pragma omp atomic read
    b = RH->sh->bound;
    return depth < (int)b - 1;
}

static void sh_reset(RhShared *sh, uint64_t seed) {
    sh->best_n = 0; sh->best_depth = -1; sh->bound = 0; sh->found = 0; sh->best_back = 0;
    sh->rng = seed | 1;
    sh->truncated = false; sh->stop = 0; sh->recount = false;
    if (sh->best_cap < g_tie_pool) {
        sh->best_cap = g_tie_pool;
        sh->best = xrealloc(sh->best, sh->best_cap * sizeof(Snap));
    }
}

/* Offer the current board as the furthest reached. Every board at the deepest
   reach is counted; the first g_tie_pool are kept, later ones replace a random
   kept one (reservoir sampling), so the pool is a uniform sample of them all. */
static void offer_board(void) {
    if (cannot_help(RH->n_placed)) return;
    RhShared *sh = RH->sh;
    omp_set_lock(&sh->lock);
    if (RH->n_placed > sh->best_depth || (sh->recount && RH->n_placed == sh->best_depth)) {
        sh->best_n = 0; sh->found = 0; sh->best_depth = RH->n_placed; sh->recount = false;
        sh->best_back = 0;
        __atomic_store_n(&sh->bound, (uint64_t)(sh->best_depth + 1), __ATOMIC_RELAXED);
        int gain = RH->n_placed - RH->input_placed;
        #pragma omp critical(gain)
        if (gain > g_best_gain) g_best_gain = gain;
    }
    if (RH->n_placed == sh->best_depth) {
        if (RH->far_pieces > sh->best_back) sh->best_back = RH->far_pieces;
        uint64_t k = sh->found++;
        uint64_t slot = k;
        if (k >= g_tie_pool) {
            sh->rng ^= sh->rng << 13; sh->rng ^= sh->rng >> 7; sh->rng ^= sh->rng << 17;
            slot = sh->rng % (k + 1);
        }
        if (slot < g_tie_pool) {
            snapshot(&sh->best[slot]);
            if (slot == sh->best_n) sh->best_n++;
        }
    }
    omp_unset_lock(&sh->lock);
}

/* Pick up to --ties diverse boards from the pool: the first found, then each
   time the board farthest (most pieces placed differently) from those picked,
   among the boards apart from all of them by --tie_depth. Returns how many
   picks were possible (the ties apart); picks[] holds the first `want`. */
static uint32_t select_ties(const Snap *pool, uint32_t n, uint32_t want, uint32_t *picks) {
    if (!n) return 0;
    int *mind = xmalloc(n * sizeof *mind), *newest = xmalloc(n * sizeof *newest);
    bool *ok = xmalloc(n * sizeof *ok);
    for (uint32_t i = 0; i < n; i++) { mind[i] = INT_MAX; ok[i] = true; newest[i] = snap_newest(&pool[i]); }
    uint32_t got = 0, pick = 0;
    for (;;) {
        if (got < want) picks[got] = pick;
        got++;
        ok[pick] = false;
        long far = -1; uint32_t next = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (!ok[i]) continue;
            if (!ties_apart(&pool[i], newest[i], &pool[pick], newest[pick])) { ok[i] = false; continue; }
            int d = snap_distance(&pool[i], &pool[pick]);
            if (d < mind[i]) mind[i] = d;
            if (mind[i] > far) { far = mind[i]; next = i; }
        }
        if (far < 0) break;
        pick = next;
    }
    free(mind); free(newest); free(ok);
    return got;
}

static void run_round(int round);

/* -- The closure key (--rounds 4) ------------------------------------------- */
/* The beamer's closure term (5.5): S_c free half-edges of colour c (sides of
 * unplaced pieces, plus placed sides facing an empty cell) pair up within their
 * colour in (S_c - 1)!! ways, so sum_c log((S_c - 1)!!) ranks boards that fill
 * the same cells; higher is better. Each junction formed takes 2 from its
 * colour. g_lf uses the lgamma form, defined for odd counts too. */
static float g_lf[4 * NUM_PIECES + 1];
#define GUMBEL_N 4096
static float g_gumbel[GUMBEL_N];        /* --trim: Gumbel noise by quantile, largest last */

static void lf_init(void) {
    for (int i = 0; i < GUMBEL_N; i++) g_gumbel[i] = (float)-log(-log((i + 0.5) / GUMBEL_N));
    for (int k = 0; k <= 4 * NUM_PIECES; k++)
        g_lf[k] = (float)(lgamma(k + 1.0) - 0.5 * k * log(2.0) - lgamma(0.5 * k + 1.0));
}

static inline float lf(int k) { return g_lf[k < 0 ? 0 : k]; }

static float closure_key(void) {
    double k = 0.0;
    for (int c = 1; c < NUM_COLORS_TOTAL; c++) k += lf(RH->S[c]);
    return (float)k;
}

static void s_init(void) {
    Rh *rh = RH;
    memset(rh->S, 0, sizeof rh->S);
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (used_test(rh->placed, (uint16_t)pid) || (o_no_edge && rh_zero_count(pid))) continue;
        int e[4] = { g_seed_top[pid], g_seed_right[pid], g_seed_bottom[pid], g_seed_left[pid] };
        for (int k = 0; k < 4; k++) if (e[k] > 0) rh->S[e[k]]++;
    }
    static const int dr[4] = { 1, 0, -1, 0 }, dc[4] = { 0, 1, 0, -1 };
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!rh->has[r][c]) continue;
            for (int k = 0; k < 4; k++) {
                int nr = r + dr[k], nc = c + dc[k];
                if (nr < 0 || nr >= PUZZLE_SIDE || nc < 0 || nc >= PUZZLE_SIDE || rh->has[nr][nc]) continue;
                if (o_no_edge && on_frame(nr, nc)) continue;
                int x = side_color(&rh->grid[r][c], k);
                if (x > 0) rh->S[x]++;
            }
        }
}

/* The junctions a piece at (r,c) forms with its placed neighbours; under
   --no_edge a side facing the frame needs no partner and leaves the tally alone. */
static inline void s_join(int r, int c, const Oriented *o, int delta) {
    int *S = RH->S;
    if (o_no_edge) {
        if (r == PUZZLE_SIDE-2) S[o->top]    += delta / 2;
        if (r == 1)             S[o->bottom] += delta / 2;
        if (c == PUZZLE_SIDE-2) S[o->right]  += delta / 2;
        if (c == 1)             S[o->left]   += delta / 2;
    }
    if (r+1 < PUZZLE_SIDE && RH->has[r+1][c] && o->top)    S[o->top]    += delta;
    if (r   > 0           && RH->has[r-1][c] && o->bottom) S[o->bottom] += delta;
    if (c+1 < PUZZLE_SIDE && RH->has[r][c+1] && o->right)  S[o->right]  += delta;
    if (c   > 0           && RH->has[r][c-1] && o->left)   S[o->left]   += delta;
}

/* Place only the empty cells of a chain level. The returned bit mask makes
   backtracking leave fixed prefixes and held cells untouched. */
static uint16_t level_place(int level, const uint16_t pid[], const uint8_t spin[]) {
    const int W = chain_w(), n = level_cells();
    uint16_t added = 0;
    for (int k = 0; k < n; k++) {
        int c = PUZZLE_SIDE - W + k;
        if (RH->has[level][c]) continue;
        RH->grid[level][c] = rh_oriented(pid[k], spin[k]);
        if (RH->track_S) s_join(level, c, &RH->grid[level][c], -2);
        RH->has[level][c] = true;
        RH->order[level][c] = (uint16_t)(RH->n_placed - RH->base_kept + 1 + RH->order_shift);
        take_piece(pid[k]);
        added |= (uint16_t)(1u << k);
    }
    return added;
}
static void level_remove(int level, uint16_t added) {
    const int W = chain_w();
    for (int k = W - 1; k >= 0; k--) {
        if (!(added & (uint16_t)(1u << k))) continue;
        int c = PUZZLE_SIDE - W + k;
        RH->has[level][c] = false;
        if (RH->track_S) s_join(level, c, &RH->grid[level][c], 2);
        RH->order[level][c] = 0;
        drop_piece(RH->grid[level][c].piece_id);
    }
}

/* A strip has reached its target: either the spiral is done, or the board is
   rotated and handed to the next round. Recorded either way, so a board is never
   lost because the NEXT round happened to be refuted at once. */
static void strip_done(int round) {
    RH->ct.done[round]++;
    offer_board();
    if (round >= RH->rounds) return;
    Oriented sg[PUZZLE_SIDE][PUZZLE_SIDE]; bool sh[PUZZLE_SIDE][PUZZLE_SIDE];
    uint16_t so[PUZZLE_SIDE][PUZZLE_SIDE];
    int srot = RH->rot_applied;
    memcpy(sg, RH->grid, sizeof sg); memcpy(sh, RH->has, sizeof sh);
    memcpy(so, RH->order, sizeof so);
    rotate_cw();
    run_round(round+1);
    memcpy(RH->grid, sg, sizeof RH->grid); memcpy(RH->has, sh, sizeof RH->has);
    memcpy(RH->order, so, sizeof RH->order);
    RH->rot_applied = srot;
}

/* Close the strip's top row from the precomputed chains (sorted by signature). */
static void try_close(int round, uint32_t sig) {
    const int W = chain_w();
    const RoundState *rd = &RH->rd[round];
    const BorderChain *cl = rd->close;
    const int row = rd->top_level + 1;
    size_t lo = 0, hi = rd->close_n;
    while (lo < hi) { size_t m = (lo+hi)/2; if (cl[m].sig < sig) lo = m+1; else hi = m; }
    bool any = false;
    for (size_t i = lo; i < rd->close_n && cl[i].sig == sig; i++) {
        bool clash = false;
        for (int k = 0; k < W && !clash; k++) {
            int c = PUZZLE_SIDE - W + k;
            if (RH->has[row][c]) {
                const Oriented *o = &RH->grid[row][c];
                clash = o->piece_id != cl[i].pid[k] || o->rotation != cl[i].spin[k];
            } else {
                clash = used_test(RH->placed, cl[i].pid[k]);
            }
        }
        if (clash) continue;
        uint16_t added = level_place(row, cl[i].pid, cl[i].spin);
        strip_done(round);
        level_remove(row, added);
        any = true;
        if (budget_spent()) break;
    }
    if (!any) offer_board();
}

static void push_task(int round, int level, uint32_t sig);
static void beam_push(int round, int level, uint32_t sig);
static void beam_level(int round, int level, uint32_t sig);
static void beam_starts(int round, size_t n);
static void beam_find_input_start(int round);
static uint64_t core_hash(void);
static const char *fmt_cnt(char *b, size_t n, uint64_t v);
static void strip_dfs(int round, int level, uint32_t sig);

/* The pieces and spins of record j of a cell, when it decodes and passes the
   clue guards on `level`: a cell that owes a clue takes exactly that piece and
   spin, and a clue piece goes nowhere else. */
static inline bool record_level(const Cell *cell, uint32_t j, int wall, const uint8_t bot[],
                                int level, uint16_t pids[], uint8_t spins[]) {
    Rh *const rh = RH;
    const int W = clamp_w(rh->W), c0 = PUZZLE_SIDE - W;
    uint16_t ci[MAX_W]; int term;
    if (!rh_decode(rh->db, cell, j, wall, bot, ci, &term, NULL)) return false;
    for (int i = 0; i < W - 1; i++) { pids[i] = g_cat[ci[i]].piece_id; spins[i] = g_cat[ci[i]].rotation; }
    pids[W-1]  = g_edge_term[term].piece_id;
    spins[W-1] = g_edge_term[term].rotation;
    if (g_clue_mask && rh->clue_orient >= 0) {
        for (int i = 0; i < W; i++) {
            int spin_need;
            const ClueCell *cc = rh_clue_at_frame(level, c0 + i, &spin_need);
            if (cc ? (pids[i] != cc->piece || spins[i] != (uint8_t)spin_need) : rh_is_clue_piece(pids[i]))
                return false;
        }
    }
    return true;
}

/* The levels a final-side board can still fill from `level` when the search
   from the start reaches `reach` of them: with the far end, also what that end
   can add, up to the levels left (the closure row counts as one). */
static inline int final_levels(const RoundState *rd, int level, int reach) {
    if (!rd->both) return reach;
    const int left = rd->top_level - level + 1 + (rd->close_top ? 1 : 0);
    const int t = reach + rd->far_cap;
    return t < left ? t : left;
}

static void far_run(int round, int leaf, bool measure);

/* Decode one surviving record, apply the clue guards and parity, place it and
   go one level up. True when it was placed. */
static inline bool try_record(int round, int level, const Cell *cell, uint32_t j, int wall,
                              const uint8_t bot[], uint32_t succ) {
    uint16_t pids[MAX_W]; uint8_t spins[MAX_W];
    if (!record_level(cell, j, wall, bot, level, pids, spins)) return false;

    uint16_t added = level_place(level, pids, spins);
    bool placed = false;
    if (parity_ok(round, level+1, succ)) {
        placed = true;
        strip_dfs(round, level+1, succ);
    }
    level_remove(level, added);
    return placed;
}

/* The records of one database cell, in order. Per record, in the order that
   rejects most cheaply: cached successor against the oracle, cached piece ids
   against the board, the depth bound, then the decode. */
static inline bool dfs_cell(int round, int level, uint32_t sig, int wall) {
    Rh *const rh = RH;
    RoundState *const rd = &rh->rd[round];
    const RhDb *const d = rh->db;
    const int W = clamp_w(rh->W), LC = W - o_no_edge;       /* pieces per level */
    const uint64_t fi = (uint64_t)INNER_IDX(wall) * d->nsig + sig;
    const Cell *cell = d->cells[fi];
    if (!cell) return false;
    uint8_t bot[MAX_W]; sig_bottoms_w(W, sig, bot);
    const uint32_t base = d->rec_off[fi];
    const uint32_t *succ_tab = d->succ + base;
    const uint8_t *pid_tab = d->pids + (size_t)base * (size_t)W;
    const bool depth = rd->depth_oracle;
    const bool end_check = depth && level == rd->top_level && rd->end_fixed;
    bool advanced = false;
    for (uint32_t j = 0; j < cell->n; j++) {
        if (budget_spent()) break;
        rh->nodes++;
        const uint32_t succ = succ_tab[j];
        if (succ == UINT32_MAX) continue;
        const uint8_t *p = pid_tab + (size_t)j * (size_t)W;
        bool clash = false;
        for (int i = 0; i < W && !clash; i++) clash = used_test(rh->placed, p[i]);
        if (clash) continue;
        if (depth) {
            /* A fixed suffix may be approached without promising to reach it,
               but the last adjacent level is legal only when its seam matches. */
            if (end_check && succ != rd->end_sig) continue;
            if (cannot_help(rh->n_placed + final_levels(rd, level, 1 + lz_reach(rd, level+1, succ)) * LC))
                continue;
        } else if (!lz_live(rd, level+1, succ)) {
            continue;
        }
        advanced |= try_record(round, level, cell, j, wall, bot, succ);
        if (rh->stop_now) break;
    }
    return advanced;
}

/* --rounds 4, final side: the same records, deepest reach first, so the first
   boards found are near the deepest and the bound prunes from the start. */
static inline bool dfs_deepest_first(int round, int level, uint32_t sig) {
    Rh *const rh = RH;
    RoundState *const rd = &rh->rd[round];
    const RhDb *const d = rh->db;
    const int W = clamp_w(rh->W), LC = W - o_no_edge, wall = rd->wall[level];
    const uint64_t fi = (uint64_t)INNER_IDX(wall) * d->nsig + sig;
    const Cell *cell = d->cells[fi];
    if (!cell) return false;
    uint8_t bot[MAX_W]; sig_bottoms_w(W, sig, bot);
    const uint32_t base = d->rec_off[fi];
    const uint32_t *succ_tab = d->succ + base;
    const uint8_t *pid_tab = d->pids + (size_t)base * (size_t)W;
    const bool end_check = level == rd->top_level && rd->end_fixed;
    uint32_t *buf = rh->ord + (size_t)level * rh->ord_per;
    uint8_t *rch = rh->ord_reach + (size_t)level * rh->ord_per;
    uint32_t n = 0, cnt[NLV + 2] = {0};
    for (uint32_t j = 0; j < cell->n; j++) {
        if (budget_spent()) return false;
        rh->nodes++;
        const uint32_t succ = succ_tab[j];
        if (succ == UINT32_MAX) continue;
        if (end_check && succ != rd->end_sig) continue;
        const uint8_t *p = pid_tab + (size_t)j * (size_t)W;
        bool clash = false;
        for (int i = 0; i < W && !clash; i++) clash = used_test(rh->placed, p[i]);
        if (clash) continue;
        const int reach = 1 + lz_reach(rd, level+1, succ);
        if (cannot_help(rh->n_placed + final_levels(rd, level, reach) * LC)) continue;
        buf[n] = j; rch[n] = (uint8_t)reach; cnt[reach]++; n++;
    }
    bool advanced = false;
    for (int r = NLV + 1; r >= 1 && !rh->stop_now; r--) {
        if (!cnt[r]) continue;
        if (cannot_help(rh->n_placed + final_levels(rd, level, r) * LC)) break;
        for (uint32_t k = 0; k < n && !rh->stop_now; k++) {
            if (rch[k] != r) continue;
            advanced |= try_record(round, level, cell, buf[k], wall, bot, succ_tab[buf[k]]);
        }
    }
    return advanced;
}

/* Fill levels bottom-up. */
static void strip_dfs(int round, int level, uint32_t sig) {
    Rh *const rh = RH;
    RoundState *const rd = &rh->rd[round];
    if (budget_spent()) return;
    if (rh->beam_on && round < rh->rounds) {
        if (rh->n_placed > rh->beam_from) { beam_push(round, level - 1, sig); return; }
        if (level <= rd->top_level) { beam_level(round, level, sig); return; }
    }
    if (rh->collecting && round == 1 && level == rh->split_level) {
        push_task(round, level, sig);
        return;
    }
    if (level > rd->top_level) {
        if (rd->close_top) try_close(round, sig);
        else strip_done(round);
        return;
    }
    const int W = clamp_w(rh->W);
    for (int c = PUZZLE_SIDE - W; c < PUZZLE_SIDE; c++)
        if (rh->has[level][c]) { offer_board(); return; }
    bool advanced = false;
    if (rd->depth_oracle && rh->rounds == 4 && !rd->wall_any[level]) {
        advanced = dfs_deepest_first(round, level, sig);
    } else {
        int w0, w1; wall_range(rd, level, &w0, &w1);
        for (int wall = w0; wall <= w1 && !rh->stop_now; wall++)
            if (color_is_inner(wall)) advanced |= dfs_cell(round, level, sig, wall);
    }
    if (!advanced) offer_board();
    if (rd->both) far_run(round, level, false);
}

/* -- The final side's far end ------------------------------------------------ */
/* A final side that ends on a corner closure is also grown from that corner,
 * level by level towards its start, from every node of the search from its
 * start (after that node's subtree): the pieces of both ends count. The far
 * end leaves at least the node's next level empty, so every board has one
 * split, the first empty level, and is offered once; complete sides come from
 * the start alone. The database is keyed by a level's bottom signature; a
 * reverse index lists its records by wall and top signature. The forward
 * search's bound adds the most levels the far end can place (far_cap, measured
 * once per strip entry with the pieces free then), so the search stays exact. */

static void rv_build(RhDb *d) {
    const uint64_t nk = d->ncell;
    const size_t ob = ((size_t)nk + 1u) * sizeof(uint32_t);
    const size_t rbytes = ((size_t)d->records + 1u) * sizeof(uint32_t);
    if (d->rv_off_bytes < ob) {
        if (d->rv_off) munmap(d->rv_off, d->rv_off_bytes);
        d->rv_off = arena_map(ob); d->rv_off_bytes = ob;
    }
    if (d->rv_rec_bytes < rbytes) {
        if (d->rv_rec) munmap(d->rv_rec, d->rv_rec_bytes);
        d->rv_rec = arena_map(rbytes); d->rv_rec_bytes = rbytes;
    }
    uint32_t *off = d->rv_off;
    memset(off, 0, ob);
    for (uint64_t fi = 0; fi < nk; fi++) {
        const Cell *cell = d->cells[fi];
        if (!cell) continue;
        const uint64_t wk = fi / d->nsig * d->nsig;
        const uint32_t *sc = d->succ + d->rec_off[fi];
        for (uint32_t j = 0; j < cell->n; j++) if (sc[j] != UINT32_MAX) off[wk + sc[j] + 1]++;
    }
    for (uint64_t k = 0; k < nk; k++) off[k+1] += off[k];
    for (uint64_t fi = 0; fi < nk; fi++) {
        const Cell *cell = d->cells[fi];
        if (!cell) continue;
        const uint64_t wk = fi / d->nsig * d->nsig;
        const uint32_t g0 = d->rec_off[fi];
        for (uint32_t j = 0; j < cell->n; j++) {
            const uint32_t sc = d->succ[g0 + j];
            if (sc != UINT32_MAX) d->rv_rec[off[wk + sc]++] = g0 + j;
        }
    }
    memmove(off + 1, off, (size_t)nk * sizeof(uint32_t));
    off[0] = 0;
}

/* Built once per database, by whichever thread needs it first. */
static void rv_ensure(RhDb *d) {
    if (__atomic_load_n(&d->rv_ready, __ATOMIC_ACQUIRE)) return;
    #pragma omp critical(rv_build)
    {
        if (!d->rv_ready) { rv_build(d); __atomic_store_n(&d->rv_ready, true, __ATOMIC_RELEASE); }
    }
}

/* The cell holding global record g, whose wall index is w. */
static inline uint64_t rv_cell(const RhDb *d, uint32_t w, uint32_t g) {
    uint64_t lo = (uint64_t)w * d->nsig, hi = lo + d->nsig;   /* last fi with rec_off[fi] <= g */
    while (hi - lo > 1) {
        const uint64_t m = (lo + hi) / 2;
        if (d->rec_off[m] <= g) lo = m; else hi = m;
    }
    return lo;
}

/* Place level L from the far end: the records whose top shows s, down to the
   floor. */
static void far_dfs(int round, int L, uint32_t s) {
    Rh *const rh = RH;
    const RoundState *const rd = &rh->rd[round];
    const RhDb *const d = rh->db;
    const int W = clamp_w(rh->W), LC = W - o_no_edge;
    const int lowest = rh->far_floor;
    bool advanced = false;
    if (L >= lowest && !budget_spent()) {
        const int more = L - lowest + 1;
        const bool skip = rh->far_measure ? rh->far_depth + more <= rh->far_best
                                          : cannot_help(rh->n_placed + more * LC);
        const int wall = rd->wall[L];
        if (!skip && color_is_inner(wall)) {
            const uint32_t w = (uint32_t)INNER_IDX(wall);
            const uint64_t k = (uint64_t)w * d->nsig + s;
            for (uint32_t x = d->rv_off[k]; x < d->rv_off[k+1] && !rh->stop_now; x++) {
                if (rh->far_measure && rh->far_best >= rh->far_lim) break;
                if (budget_spent()) break;
                rh->nodes++;
                const uint32_t g = d->rv_rec[x];
                const uint8_t *p = d->pids + (size_t)g * (size_t)W;
                bool clash = false;
                for (int i = 0; i < W && !clash; i++) clash = used_test(rh->placed, p[i]);
                if (clash) continue;
                const uint64_t fi = rv_cell(d, w, g);
                const uint32_t b = (uint32_t)(fi % d->nsig);
                uint8_t bot[MAX_W]; sig_bottoms_w(W, b, bot);
                uint16_t pids[MAX_W]; uint8_t spins[MAX_W];
                if (!record_level(d->cells[fi], g - d->rec_off[fi], wall, bot, L, pids, spins)) continue;
                const uint16_t added = level_place(L, pids, spins);
                const int n = __builtin_popcount(added);
                rh->far_pieces += n; rh->far_depth++;
                if (rh->far_depth > rh->far_best) rh->far_best = rh->far_depth;
                far_dfs(round, L - 1, b);
                rh->far_depth--; rh->far_pieces -= n;
                level_remove(L, added);
                advanced = true;
            }
        }
    }
    if (!advanced && !rh->far_measure && rh->far_pieces > 0) offer_board();
}

/* Grow the final side from its far end, above level `leaf`, the first level the
   search from its start has not placed (its first: none placed). measure: only find the
   most levels it can place (far_best). Without edges there are thousands of
   closing chains: measuring notes what each can add, and the search tries only
   those that can still tie the deepest board. */
static void far_run(int round, int leaf, bool measure) {
    Rh *const rh = RH;
    RoundState *const rd = &rh->rd[round];
    const int W = chain_w(), LC = level_cells(), cap = final_levels(rd, leaf, 0);
    if (!measure && cannot_help(rh->n_placed + cap * LC)) return;
    rv_ensure(rh->db);
    /* measuring: down to the first level the start places, pieces free now */
    rh->far_floor = measure ? (rd->start_level > 1 ? rd->start_level : 1) : leaf + 1;
    rh->far_measure = measure; rh->far_depth = 0; rh->far_best = 0;
    rh->far_from = rh->n_placed - rh->base_kept + 1 + rh->order_shift;
    rh->far_lim = rd->top_level - rh->far_floor + 2;
    int most = 0;                       /* measuring: over all closing chains */
    /* the corner first: the closure chains, as try_close() places them */
    const int row = rd->top_level + 1;
    for (size_t t = 0; t < rd->close_n && !rh->stop_now; t++) {
        if (measure && !o_no_edge && most >= rh->far_lim) break;
        if (budget_spent()) break;
        BorderChain *cl = &rd->close[o_no_edge && !measure ? rd->far_ord[t] : t];
        const int can = o_no_edge && cl->reach < cap ? cl->reach : cap;
        if (!measure && cannot_help(rh->n_placed + can * LC)) break;
        bool clash = false;
        for (int k = 0; k < W && !clash; k++) {
            const int c = PUZZLE_SIDE - W + k;
            if (rh->has[row][c]) {
                const Oriented *o = &rh->grid[row][c];
                clash = o->piece_id != cl->pid[k] || o->rotation != cl->spin[k];
            } else {
                clash = used_test(rh->placed, cl->pid[k]);
            }
        }
        if (clash) continue;
        const uint16_t added = level_place(row, cl->pid, cl->spin);
        const int n = __builtin_popcount(added);
        if (o_no_edge) rh->far_best = 0;
        rh->far_pieces += n; rh->far_depth++;
        if (rh->far_depth > rh->far_best) rh->far_best = rh->far_depth;
        far_dfs(round, row - 1, cl->sig);
        rh->far_depth--; rh->far_pieces -= n;
        level_remove(row, added);
        if (rh->far_best > most) most = rh->far_best;
        if (measure && o_no_edge) cl->reach = (uint8_t)rh->far_best;
    }
    rh->far_best = most;
    if (!measure || !o_no_edge) return;
    if (rd->far_ord_cap < rd->close_n) {
        rd->far_ord_cap = rd->close_n;
        rd->far_ord = xrealloc(rd->far_ord, rd->far_ord_cap * sizeof(uint32_t));
    }
    size_t at = 0;
    for (int d = most; d >= 0; d--)
        for (size_t i = 0; i < rd->close_n; i++) if (rd->close[i].reach == d) rd->far_ord[at++] = (uint32_t)i;
}

/* --no_edge, final side: the levels the search from its start can really place
   from `level` on, with the pieces free now. There are thousands of starting
   chains, and the colour bound says little about them. */
static int near_levels(const RoundState *rd, int level, uint32_t sig, int best) {
    Rh *const rh = RH;
    const RhDb *const d = rh->db;
    const int W = clamp_w(rh->W);
    if (level > rd->top_level) return rd->close_top ? 1 : 0;    /* the closing row may fit */
    if (!color_is_inner(rd->wall[level])) return 0;
    const uint64_t fi = (uint64_t)INNER_IDX(rd->wall[level]) * d->nsig + sig;
    const Cell *cell = d->cells[fi];
    if (!cell) return 0;
    uint8_t bot[MAX_W]; sig_bottoms_w(W, sig, bot);
    int most = 0;
    for (uint32_t j = 0; j < cell->n && most < best && !budget_spent(); j++) {
        const uint8_t *p = d->pids + (size_t)(d->rec_off[fi] + j) * (size_t)W;
        bool clash = d->succ[d->rec_off[fi] + j] == UINT32_MAX;
        for (int i = 0; i < W && !clash; i++) clash = used_test(rh->placed, p[i]);
        uint16_t pids[MAX_W]; uint8_t spins[MAX_W];
        if (clash || !record_level(cell, j, rd->wall[level], bot, level, pids, spins)) continue;
        rh->nodes++;
        const uint16_t added = level_place(level, pids, spins);
        const int n = 1 + near_levels(rd, level + 1, d->succ[d->rec_off[fi] + j], best - 1);
        level_remove(level, added);
        if (n > most) most = n;
    }
    return most;
}

/* -- Strip geometry -------------------------------------------------------- */

static int level_occupancy(int level) {
    int n = 0;
    for (int c = PUZZLE_SIDE-RH->W; c < PUZZLE_SIDE; c++) n += RH->has[level][c] ? 1 : 0;
    return n;
}

/* Signature exposed above (top) or required below (bottom) a complete level. */
static bool fixed_level_signature(int level, bool bottom, uint32_t *out) {
    int inner[MAX_W];
    for (int k = 0; k < chain_w()-1; k++) {
        const Oriented *o = &RH->grid[level][PUZZLE_SIDE-RH->W+k];
        int color = bottom ? o->bottom : o->top;
        if (!color_is_inner(color)) return false;
        inner[k] = INNER_IDX(color);
    }
    const Oriented *t = &RH->grid[level][PUZZLE_SIDE-1];
    int iface = bottom ? t->bottom : t->top;
    if (!color_is_edge_iface(iface)) return false;
    *out = sig_make(inner, iface);
    return true;
}

static void geometry_reset(RoundState *rd) {
    memset(rd->wall_any, 0, sizeof rd->wall_any);
    rd->start_kind = START_BORDER; rd->start_level = 1 + o_no_edge; rd->start_sig = 0;
    rd->relaxed_hold = false;
    rd->prefix_n = 0; rd->suffix_n = 0;
    rd->end_fixed = false; rd->end_sig = 0;
    rd->depth_oracle = false;
    rd->both = false; rd->far_cap = 0;
    rd->corner_tail = -1;
}

/* The first level a strip places (the open level, the first after a fixed
   prefix, or the border chain's). */
static inline int first_level(const RoundState *rd) {
    return rd->start_kind == START_PREFIX ? rd->start_level : rd->start_level - 1;
}

/* Read the walls of the strip's levels from the column left of it. */
static bool read_walls(RoundState *rd) {
    const int wall_col = PUZZLE_SIDE - 1 - RH->W;
    for (int r = 0; r <= MAX_LEVEL+1; r++) rd->wall[r] = 0;
    for (int r = first_level(rd); r <= rd->top_level; r++) {
        if (rd->wall_any[r]) continue;
        if (!RH->has[r][wall_col]) return false;
        rd->wall[r] = RH->grid[r][wall_col].right;
    }
    return true;
}

/* --rounds 4 keeps only the core (rows and columns W..15-W). In each round's
   frame: round 1 fills rows W..15-W, starting open beside the core's corner;
   rounds 2 and 3 start with a border chain at a corner and end at the core's
   far row; round 4, the final side, fills its whole band from a border chain
   and closes the corner under round 1's first level. With the base kept
   (--keep_base), round 1 starts on it at level 1 instead, its levels below the
   core free on the left, and round 4 ends on the W x W block they form. */
static bool strip_geometry4(int round) {
    RoundState *rd = &RH->rd[round];
    const int W = chain_w(), hi = PUZZLE_SIDE - 1 - W, close = PUZZLE_SIDE - 1 - o_no_edge;
    geometry_reset(rd);
    int last = hi;
    if (round == 1) {
        rd->corner_tail = o_no_edge ? -1 : 0;
        if (RH->base_ok) {
            rd->start_kind = START_PREFIX; rd->start_level = 1; rd->prefix_n = 1;
            if (!fixed_level_signature(0, false, &rd->start_sig)) return false;
            for (int r = 1; r < W; r++) rd->wall_any[r] = true;
        } else {
            rd->start_kind = START_OPEN;
            rd->start_level = W + 1;        /* level W is enumerated whole */
        }
    } else if (round == 2) {
        rd->corner_tail = o_no_edge ? -1 : 1;
    } else if (round == 4) {
        last = close;
        if (RH->base_ok && !RH->lift) {
            for (int r = hi + 1; r < PUZZLE_SIDE; r++) if (level_occupancy(r) != W) return false;
            rd->suffix_n = W;
            last = hi;
        }
        if (g_stop_level >= 0 && g_stop_level < last) last = g_stop_level;
        else if (RH->base_ok && !RH->lift) {
            if (!fixed_level_signature(hi + 1, true, &rd->end_sig)) return false;
            rd->end_fixed = true;
        }
        rd->depth_oracle = g_stop_level < 0;
    }
    rd->close_top = last == close;
    rd->top_level = rd->close_top ? close - 1 : last;
    return read_walls(rd);
}

/* Derive the active right strip in the current frame: rounds 1..3 start with a
   free border chain and end at the wall's top (or the held half). */
static bool strip_geometry(int round) {
    if (RH->rounds == 4) return strip_geometry4(round);
    RoundState *rd = &RH->rd[round];
    const int wall_col = PUZZLE_SIDE - 1 - chain_w(), close = PUZZLE_SIDE - 1 - o_no_edge;
    const int rounds = RH->rounds;
    geometry_reset(rd);

    int wall_top = -1;
    for (int r = o_no_edge; r < PUZZLE_SIDE && RH->has[r][wall_col]; r++) wall_top = r;
    if (wall_top < 1 + o_no_edge) return false;
    for (int r = 0; r <= wall_top; r++) {
        if (RH->hold_active && round == rounds && r >= HOLD_SPLIT) continue;
        if (level_occupancy(r) != 0) return false;
    }

    int last = wall_top;
    if (RH->hold_active && round == rounds) {
        if (HOLD_SPLIT > wall_top) return false;
        last = HOLD_SPLIT - 1;
        rd->relaxed_hold = true;
    }
    /* --stop_row applies to the final side only: earlier sides must finish or
       they cannot build the wall the next rotation needs. */
    if (round == rounds && g_stop_level >= 0 && g_stop_level < last) last = g_stop_level;
    if (last < 0) return false;
    rd->close_top = wall_top == close && last == close;
    rd->top_level = rd->close_top ? close - 1 : last;
    /* Earlier sides and an explicit stop row must be completed. Otherwise the
       final side maximizes exact prefix depth (a held half is a ceiling). */
    rd->depth_oracle = (round == rounds && g_stop_level < 0);
    return read_walls(rd);
}

/* -- One round ------------------------------------------------------------- */

static void note_refuted(int round, int level, const char *what) {
    if (RH->ct.refuted_what) return;
    RH->ct.refuted_what = what;
    RH->ct.refuted_round = round;
    RH->ct.refuted_level = level;
}

static uint64_t g_cur_board_serial(void);

/* START_OPEN: every record at the open level whose left colour is the wall's,
   whatever its bottom colours, that survives the filters of strip_dfs, sorted
   best closure key first (enumeration order among equals). Returns the
   records tried; rd->os_n holds the starts. */
static int cmp_open(const void *a, const void *b) {
    const OpenStart *x = a, *y = b;
    if (x->key != y->key) return x->key < y->key ? 1 : -1;
    return (x->rec > y->rec) - (x->rec < y->rec);
}

static void open_decode(const RoundState *rd, const OpenStart *o, uint16_t pid[], uint8_t spin[],
                        uint32_t *succ, uint16_t ci_out[]) {
    const RhDb *d = RH->db;
    const int W = chain_w(), wall = rd->wall[rd->start_level - 1];
    const uint64_t fi = (uint64_t)INNER_IDX(wall) * d->nsig + o->sig;
    uint8_t bot[MAX_W]; sig_bottoms_w(W, o->sig, bot);
    uint16_t ci[MAX_W] = {0}; int term = 0;
    rh_decode(d, d->cells[fi], o->rec - d->rec_off[fi], wall, bot, ci, &term, succ);
    for (int i = 0; i < W - 1; i++) { pid[i] = g_cat[ci[i]].piece_id; spin[i] = g_cat[ci[i]].rotation; }
    pid[W-1] = g_edge_term[term].piece_id; spin[W-1] = g_edge_term[term].rotation;
    if (ci_out) memcpy(ci_out, ci, sizeof ci);
}

static size_t open_starts(int round) {
    Rh *const rh = RH;
    RoundState *rd = &rh->rd[round];
    const RhDb *d = rh->db;
    const int W = chain_w(), level = rd->start_level - 1, c0 = PUZZLE_SIDE - W;
    const int wall = rd->wall[level];
    rd->os_n = 0;
    size_t tried = 0;
    for (int i = 0; i < W; i++) if (rh->has[level][c0+i]) return 0;
    if (!color_is_inner(wall)) return 0;
    const double k0 = closure_key();
    for (uint32_t sig = 0; sig < d->nsig; sig++) {
        const uint64_t fi = (uint64_t)INNER_IDX(wall) * d->nsig + sig;
        const Cell *cell = d->cells[fi];
        if (!cell) continue;
        const uint32_t base = d->rec_off[fi];
        const uint8_t *pid_tab = d->pids + (size_t)base * (size_t)W;
        for (uint32_t j = 0; j < cell->n; j++) {
            const uint32_t succ = d->succ[base + j];
            if (succ == UINT32_MAX) continue;
            const uint8_t *p = pid_tab + (size_t)j * (size_t)W;
            bool clash = false;
            for (int i = 0; i < W && !clash; i++) clash = used_test(rh->placed, p[i]);
            if (clash) continue;
            tried++;
            if (!lz_live(rd, level + 1, succ)) continue;
            OpenStart o = { base + j, sig, 0.0f };
            uint16_t pid[MAX_W], ci[MAX_W]; uint8_t spin[MAX_W]; uint32_t s2;
            open_decode(rd, &o, pid, spin, &s2, ci);
            bool bad = false;
            for (int i = 0; i < W && !bad && g_clue_mask && rh->clue_orient >= 0; i++) {
                int spin_need;
                const ClueCell *cc = rh_clue_at_frame(level, c0 + i, &spin_need);
                bad = cc ? (pid[i] != cc->piece || spin[i] != (uint8_t)spin_need) : rh_is_clue_piece(pid[i]);
            }
            if (bad) continue;
            /* its junctions: the wall, then each piece with the next */
            int jc[MAX_W]; jc[0] = wall;
            for (int i = 0; i < W - 1; i++) jc[i+1] = g_cat[ci[i]].right;
            double k = k0;
            for (int i = 0; i < W; i++) {
                const int by = o_no_edge && i == W - 1 ? 1 : 2;     /* 1: it faces the frame */
                k += lf(rh->S[jc[i]] - by) - lf(rh->S[jc[i]]); rh->S[jc[i]] -= by;
            }
            for (int i = 0; i < W; i++) rh->S[jc[i]] += o_no_edge && i == W - 1 ? 1 : 2;
            o.key = (float)k;
            if (rd->os_n == rd->os_cap) {
                rd->os_cap = rd->os_cap ? rd->os_cap * 2 : 4096;
                rd->os = xrealloc(rd->os, rd->os_cap * sizeof(OpenStart));
            }
            rd->os[rd->os_n++] = o;
        }
    }
    qsort(rd->os, rd->os_n, sizeof(OpenStart), cmp_open);
    return tried;
}

/* The search below a ready strip: the fixed prefix, every open start, or every
   live start chain. Under the split this runs once to collect round-1 subtrees
   instead. */
static void strip_search(int round, size_t alive) {
    RoundState *rd = &RH->rd[round];
    if (rd->start_kind == START_PREFIX) { strip_dfs(round, rd->start_level, rd->start_sig); return; }
    if (RH->beam_on && round < RH->rounds) { beam_starts(round, alive); return; }
    if (rd->start_kind == START_OPEN) {
        const int lv = rd->start_level - 1;
        for (size_t b = 0; b < alive; b++) {
            if (budget_spent()) break;
            uint16_t pid[MAX_W]; uint8_t spin[MAX_W]; uint32_t succ;
            open_decode(rd, &rd->os[b], pid, spin, &succ, NULL);
            uint16_t added = level_place(lv, pid, spin);
            strip_dfs(round, rd->start_level, succ);
            level_remove(lv, added);
        }
        return;
    }
    const int l0 = first_level(rd);
    for (size_t b = 0; b < alive; b++) {
        if (budget_spent()) break;
        const BorderChain *bc = &rd->bc[b];
        if (rd->depth_oracle && cannot_help(RH->n_placed + final_levels(rd, l0, bc->reach) * level_cells())) continue;
        uint16_t added = level_place(l0, bc->pid, bc->spin);
        strip_dfs(round, l0 + 1, bc->sig);
        level_remove(l0, added);
    }
    if (rd->both) far_run(round, l0, false);
}

static void split_round1(size_t alive);

static const char *k_start_name[3] = { "border", "open", "prefix" };

/* A strip entry's geometry, closure chains and oracle. */
enum { READY_OK, READY_NO_GEOMETRY, READY_NO_CLOSURE };
static int strip_ready(int round) {
    RoundState *rd = &RH->rd[round];
    if (!strip_geometry(round)) return READY_NO_GEOMETRY;
    if (rd->close_top) {
        enumerate_border_row(rd->top_level + 1, 0, RH->placed, &rd->close, &rd->close_n, &rd->close_cap);
        qsort(rd->close, rd->close_n, sizeof(BorderChain), cmp_bc_sig);
        if (!rd->close_n && !rd->depth_oracle) return READY_NO_CLOSURE;
        oracle_seed_closure(round);
    } else {
        rd->close_n = 0;
        rd->seed_n = 0; rd->seed_key = 0; rd->seed_valid = false;
    }
    double t0 = omp_get_wtime();
    oracle_prepare(round, g_cur_board_serial());
    parity_prepare(round);
    RH->ct.oracle_sec += omp_get_wtime() - t0;
    return READY_OK;
}

static void do_strip_in(int round);

/* The W x W block of the kept base and round 1's first W-1 levels: in round
   4's frame its last W levels (the corner block). Lifted for round 4, put back
   after it. */
static void block_lift(bool lift) {
    Rh *const rh = RH;
    const int W = chain_w();
    for (int i = 0; i < W; i++) {
        const int r = PUZZLE_SIDE - W + i;
        if (lift) {
            uint16_t all = 0;
            for (int k = 0; k < W; k++) {
                rh->lift_grid[i][k] = rh->grid[r][PUZZLE_SIDE - W + k];
                rh->lift_order[i][k] = rh->order[r][PUZZLE_SIDE - W + k];
                if (rh->has[r][PUZZLE_SIDE - W + k]) all |= (uint16_t)(1u << k);
            }
            level_remove(r, all);
        } else {
            uint16_t pid[MAX_W]; uint8_t spin[MAX_W];
            for (int k = 0; k < W; k++) { pid[k] = rh->lift_grid[i][k].piece_id; spin[k] = rh->lift_grid[i][k].rotation; }
            level_place(r, pid, spin);
            for (int k = 0; k < W; k++) rh->order[r][PUZZLE_SIDE - W + k] = rh->lift_order[i][k];
        }
    }
}

static void do_strip(int round) {
    const bool lift = RH->lift && round == RH->rounds;
    const int W = chain_w();
    if (lift) { block_lift(true); RH->order_shift = W * W; }
    do_strip_in(round);
    if (lift) { RH->order_shift = 0; block_lift(false); }
}

static void do_strip_in(int round) {
    RoundState *rd = &RH->rd[round];
    bool log = g_verbose && RH->verbose_seen[round]++ == 0;
    const char *side = side_text(g_reverse, RH->rotate, round);
    double t0 = omp_get_wtime();
    const int ready = strip_ready(round);
    if (ready == READY_NO_GEOMETRY) {
        if (log)
            printf("[round] line=%u n=%d side=%s status=NO_GEOMETRY placed=%d\n",
                   RH->line_id, round, side, RH->n_placed);
        offer_board();
        return;
    }
    RH->ct.strips[round]++;

    int first_new = first_level(rd);
    int last = rd->close_top ? rd->top_level + 1 : rd->top_level;
    if (log) {
        int sr0, sr1, sc0, sc1;
        box_to_orig(first_new, last, PUZZLE_SIDE-RH->W, PUZZLE_SIDE-1,
                    RH->rot_applied, &sr0, &sr1, &sc0, &sc1);
        printf("[round] line=%u n=%d side=%s levels=%d..%d start=%s suffix=%d closure=%d "
               "oracle=%s%s input_box=%d..%d,%d..%d hold=%d\n",
               RH->line_id, round, side, first_new, last, k_start_name[rd->start_kind], rd->suffix_n,
               rd->close_top ? 1 : 0, rd->depth_oracle ? "depth" : "endpoint",
               rd->corner_tail >= 0 ? "+corner" : "", sr0, sr1, sc0, sc1, rd->relaxed_hold ? 1 : 0);
    }

    if (ready == READY_NO_CLOSURE) {
        if (log)
            printf("[round] line=%u n=%d side=%s status=NO_CLOSURE placed=%d\n",
                   RH->line_id, round, side, RH->n_placed);
        note_refuted(round, rd->top_level + 1, "no closing corner chain");
        offer_board();
        return;
    }

    size_t raw = 0, alive = 0;
    if (rd->start_kind == START_OPEN) {
        if (!RH->beam_on) raw = open_starts(round);
        else if (rd->os_serial != RH->serial4) {        /* once for all beams of the search */
            raw = open_starts(round);
            beam_find_input_start(round);
            rd->os_serial = RH->serial4;
        }
        alive = rd->os_n;
        if (log)
            printf("[oracle] line=%u round=%d mode=endpoint open_starts=%zu/%zu states_evaluated=%" PRIu64
                   " sec=%.3f\n", RH->line_id, round, alive, raw, rd->oc.evals, omp_get_wtime()-t0);
        if (!alive) {
            if (log)
                printf("[round] line=%u n=%d side=%s status=COLOR_DEAD level=%d placed=%d\n",
                       RH->line_id, round, side, first_new, RH->n_placed);
            note_refuted(round, first_new, "colour alone");
            offer_board();
            return;
        }
    } else if (rd->depth_oracle) {
        rd->both = !o_one_end && round == RH->rounds && rd->close_top && !rd->relaxed_hold;
        rd->far_cap = 0;
        if (rd->both) { far_run(round, first_new, true); rd->far_cap = RH->far_best; }
        int reach0 = 0;
        if (rd->start_kind == START_PREFIX) {
            reach0 = lz_reach(rd, rd->start_level, rd->start_sig);
        } else {
            enumerate_border_row(first_new, 2, RH->placed, &rd->bc, &rd->bc_n, &rd->bc_cap);
            raw = alive = rd->bc_n;
            for (size_t i = 0; i < raw; i++) {
                int more = lz_reach(rd, rd->start_level, rd->bc[i].sig);
                if (o_no_edge && !cannot_help(RH->n_placed + final_levels(rd, first_new, 1 + more) * level_cells())) {
                    const uint16_t added = level_place(first_new, rd->bc[i].pid, rd->bc[i].spin);
                    more = near_levels(rd, rd->start_level, rd->bc[i].sig, more);
                    level_remove(first_new, added);
                }
                rd->bc[i].reach = (uint8_t)(1 + more);
                if (rd->bc[i].reach > reach0) reach0 = rd->bc[i].reach;
            }
            qsort(rd->bc, raw, sizeof(BorderChain), cmp_bc_reach);
        }
        if (log)
            printf("[oracle] line=%u round=%d mode=depth starts=%zu max_levels=%d far_levels=%d sec=%.3f\n",
                   RH->line_id, round, raw, reach0, rd->both ? rd->far_cap : -1, omp_get_wtime()-t0);
        if (rd->start_kind == START_BORDER && !alive) {
            if (log)
                printf("[round] line=%u n=%d side=%s status=NO_START placed=%d\n",
                       RH->line_id, round, side, RH->n_placed);
            note_refuted(round, first_new, "no start chain");
            offer_board();
            if (rd->both) far_run(round, first_new, false);
            return;
        }
    } else {
        bool live;
        if (rd->start_kind == START_PREFIX) {
            live = lz_live(rd, rd->start_level, rd->start_sig);
        } else {
            enumerate_border_row(first_new, 2, RH->placed, &rd->bc, &rd->bc_n, &rd->bc_cap);
            raw = rd->bc_n;
            if (RH->beam_on) alive = raw;       /* beam_starts() tests those it takes */
            else
                for (size_t i = 0; i < raw; i++)
                    if (lz_live(rd, rd->start_level, rd->bc[i].sig)) rd->bc[alive++] = rd->bc[i];
            rd->bc_n = alive;
            live = alive > 0;
        }
        if (log)
            printf("[oracle] line=%u round=%d mode=endpoint starts=%zu/%zu states_evaluated=%" PRIu64
                   " sec=%.3f\n", RH->line_id, round, alive, raw, rd->oc.evals, omp_get_wtime()-t0);
        if (!live) {
            int at = rd->start_level;
            if (log)
                printf("[round] line=%u n=%d side=%s status=COLOR_DEAD level=%d placed=%d\n",
                       RH->line_id, round, side, at, RH->n_placed);
            note_refuted(round, at, "colour alone");
            offer_board();
            return;
        }
    }

    if (round == 1 && g_split && !RH->beam_on && !omp_in_parallel() && g_nthreads > 1) split_round1(alive);
    else strip_search(round, alive);
}

/* One round: bail on the budget, otherwise search this rotation's strip. */
static void run_round(int round) {
    if (round > RH->rounds) return;
    if (budget_spent()) return;
    do_strip(round);
}

/* -- Search-parallel split of round 1 ---------------------------------------- */
/* With fewer boards than threads, round 1 is cut at a level deep enough to give
 * every thread many subtrees; each thread copies the board, replays a subtree's
 * prefix and searches it, sharing the best list and its pruning bound. */

static Rh **g_ctx = NULL;               /* per thread: the board context */
static Rh **g_wctx = NULL;              /* per thread: a split worker */
static RhDb *g_dbs = NULL;              /* per thread: its chain database */
static RhDb *g_bases = NULL;            /* per thread: a family's shared one */
static RhDb g_all;                      /* --trim, W = 5: one for every thread and board */

/* Oracle tables depend on the database and on what oracle_prepare() hashes. */
/* What the oracle caches belong to: the database, or, when every board shares
   one, the search. */
static uint64_t g_cur_board_serial(void) { return RH->db == &g_all ? RH->serial4 : RH->db->gen; }

static void push_task(int round, int level, uint32_t sig) {
    (void)round;
    Rh *rh = RH;
    if (rh->task_n == rh->task_cap) {
        rh->task_cap = rh->task_cap ? rh->task_cap * 2 : 1024;
        rh->tasks = xrealloc(rh->tasks, rh->task_cap * sizeof(SplitTask));
    }
    SplitTask *t = &rh->tasks[rh->task_n++];
    const int W = chain_w();
    for (int l = 0; l < level; l++)
        for (int k = 0; k < W; k++) {
            t->pid[l][k]  = rh->grid[l][PUZZLE_SIDE-W+k].piece_id;
            t->spin[l][k] = rh->grid[l][PUZZLE_SIDE-W+k].rotation;
        }
    t->sig = sig;
}

static void ctx_board_from(Rh *w, const Rh *m) {
    memcpy(w->grid, m->grid, sizeof w->grid);
    memcpy(w->has, m->has, sizeof w->has);
    memcpy(w->order, m->order, sizeof w->order);
    memcpy(w->placed, m->placed, sizeof w->placed);
    memcpy(w->avail, m->avail, sizeof w->avail);
    memcpy(w->S, m->S, sizeof w->S);
    w->zob = m->zob;
    w->n_placed = m->n_placed;
    w->rot_applied = m->rot_applied;
}

/* Make w a worker of m: same board, its own storage for the rounds from
   own_from on (round 1's is borrowed below that: the split shares it), m's
   shared best list. */
static void ord_reserve(Rh *rh);

static void ctx_fork(Rh *w, const Rh *m, int own_from) {
    RoundState own[NRD]; memcpy(own, w->rd, sizeof own);
    RoundState stash = w->rd1_own ? own[1] : w->rd1_stash;
    RoundState tail[2]; memcpy(tail, w->tail, sizeof tail);
    uint32_t *ord = w->ord; uint8_t *ord_reach = w->ord_reach; size_t ord_cap = w->ord_cap;
    SplitTask *tk = w->tasks; size_t tcap = w->task_cap;
    BeamVec kids = w->kids;
    BeamCand *cand = w->cand; const size_t cand_cap = w->cand_cap;
    RhShared keep_sh; memcpy(&keep_sh, &w->sh_own, sizeof keep_sh);
    memcpy(w, m, sizeof *w);
    memcpy(&w->sh_own, &keep_sh, sizeof keep_sh);
    for (int r = 2; r < NRD; r++) w->rd[r] = own[r];
    if (own_from == 1) w->rd[1] = stash;
    w->rd1_own = own_from == 1;
    w->rd1_stash = stash;
    w->kids = kids; w->kids.n = 0;
    w->cand = cand; w->cand_cap = cand_cap;
    /* the tails' setup is m's (read only), their oracles and memos its own */
    for (int t = 0; t < 2; t++) {
        w->tail[t].oc = tail[t].oc;
        w->tail[t].cl = tail[t].cl; w->tail[t].cl_n = tail[t].cl_n;
        w->tail[t].cl_gen = tail[t].cl_gen; w->tail[t].cl_key = tail[t].cl_key;
    }
    w->ord = ord; w->ord_reach = ord_reach; w->ord_cap = ord_cap;
    ord_reserve(w);
    w->tasks = tk; w->task_cap = tcap; w->task_n = 0;
    w->collecting = false;
    w->nodes = w->nodes_flushed = 0; w->tick = 0; w->stop_now = false;
    memset(&w->ct, 0, sizeof w->ct);
    for (int r = 0; r < NRD; r++) w->verbose_seen[r] = 1;
}

static void split_round1(size_t alive) {
    Rh *const m = RH;
    const RoundState *rd = &m->rd[1];
    int L = rd->start_level + 1;
    if (L > rd->top_level) { strip_search(1, alive); return; }
    const size_t want = (size_t)g_nthreads * 64;
    for (;;) {
        m->task_n = 0; m->collecting = true; m->split_level = L;
        strip_search(1, alive);
        m->collecting = false;
        if (m->stop_now) return;
        if (m->task_n >= want || L >= rd->top_level || m->task_n > 200000) break;
        L++;
        m->sh->recount = true;          /* the next walk meets this one's boards again */
    }
    const size_t ntask = m->task_n;
    if (!ntask) return;
    const SplitTask *tasks = m->tasks;
    const int first = first_level(rd);
    #pragma omp parallel num_threads(g_nthreads)
    {
        Rh *w = g_wctx[omp_get_thread_num()];
        ctx_fork(w, m, 2);
        RH = w;
        #pragma omp for schedule(dynamic, 1)
        for (size_t t = 0; t < ntask; t++) {
            if (w->stop_now) continue;
            ctx_board_from(w, m);
            for (int l = first; l < L; l++) level_place(l, tasks[t].pid[l], tasks[t].spin[l]);
            strip_dfs(1, L, tasks[t].sig);
        }
        uint64_t dn = w->nodes - w->nodes_flushed;
        #pragma omp atomic
        g_nodes_all += dn;
        #pragma omp critical(split_merge)
        {
            m->nodes += w->nodes; m->nodes_flushed += w->nodes;
            for (int r = 0; r < NRD; r++) { m->ct.strips[r] += w->ct.strips[r]; m->ct.done[r] += w->ct.done[r]; }
            if (!m->ct.refuted_what && w->ct.refuted_what) {
                m->ct.refuted_what = w->ct.refuted_what;
                m->ct.refuted_round = w->ct.refuted_round;
                m->ct.refuted_level = w->ct.refuted_level;
            }
        }
        RH = NULL;
    }
    RH = m;
    if (m->sh->stop) m->stop_now = true;
    if (g_verbose)
        printf("[split] line=%u level=%d tasks=%zu threads=%d\n", m->line_id, L, ntask, g_nthreads);
}

/* -- --trim: beams through rounds 1..3 --------------------------------------- */
/* Each layer places one more level on every board it keeps. A node is expanded
 * by replaying its levels on the cut board and listing the next level's records
 * (beam_level) or, at a corner, its border chains (beam_starts): every filter
 * of the exact search applies, but a child is scored before it is placed, and
 * only the best few of each board are. Children with the same future are merged
 * (same pieces placed, round, level and signature, and the same colours still
 * facing empty cells of a later round); the N best by closure key are kept,
 * ties by push order, plus the input's own path in the first beam. A corner
 * multiplies the boards by thousands, so 1 in TRIM_CORNER goes round it, with
 * that many more children each. The round-3 completions then run round 4
 * exactly, sharing the depth bound. Deterministic at any thread count: a
 * layer's children are merged in node order.
 *
 * Bare --trim samples: after a first beam with the input's path, beams whose
 * ranks carry a little Gumbel noise, so each finds other sides, until
 * --time_limit. A set of sides already searched is not searched again. */

static void board_save(BoardState *b) {
    const Rh *rh = RH;
    memcpy(b->grid, rh->grid, sizeof b->grid); memcpy(b->has, rh->has, sizeof b->has);
    memcpy(b->order, rh->order, sizeof b->order); memcpy(b->placed, rh->placed, sizeof b->placed);
    memcpy(b->avail, rh->avail, sizeof b->avail); memcpy(b->S, rh->S, sizeof b->S);
    b->zob = rh->zob; b->n_placed = rh->n_placed; b->rot_applied = rh->rot_applied;
}
static void board_load(const BoardState *b) {
    Rh *rh = RH;
    memcpy(rh->grid, b->grid, sizeof b->grid); memcpy(rh->has, b->has, sizeof b->has);
    memcpy(rh->order, b->order, sizeof b->order); memcpy(rh->placed, b->placed, sizeof b->placed);
    memcpy(rh->avail, b->avail, sizeof b->avail); memcpy(rh->S, b->S, sizeof b->S);
    rh->zob = b->zob; rh->n_placed = b->n_placed; rh->rot_applied = b->rot_applied;
}

static void bvec_push(BeamVec *v, const BeamNode *x) {
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 1024; v->v = xrealloc(v->v, v->cap * sizeof(BeamNode)); }
    v->v[v->n++] = *x;
}

/* A level just placed (frame row `level`) becomes a child of the node being
   expanded. */
static void beam_push(int round, int level, uint32_t sig) {
    Rh *const rh = RH;
    const int W = chain_w(), c0 = PUZZLE_SIDE - W;
    const BeamNode *par = rh->beam_parent >= 0 ? &rh->blog[rh->beam_parent] : NULL;
    BeamNode k;
    memset(&k, 0, sizeof k);
    k.parent = rh->beam_parent;
    k.round = (uint8_t)round; k.level = (uint8_t)level; k.sig = sig;
    bool same = !par || par->on_input;
    const int nc = level_cells();
    for (int i = 0; i < nc; i++) {
        const Oriented *o = &rh->grid[level][c0 + i];
        k.pid[i] = o->piece_id; k.spin[i] = o->rotation;
        if (same) {
            int ar, ac; frame_to_orig(level, c0 + i, rh->rot_applied, &ar, &ac);
            same = rh->input_at[ar * PUZZLE_SIDE + ac] == (int16_t)o->piece_id &&
                   rh->input_snap.rot[o->piece_id] == ((o->rotation + rh->rot_applied) & 3);
        }
    }
    k.on_input = same;
    k.rank = closure_key() + rh->push_noise;
    /* round 1's colours facing round 4: its first level's bottoms (open start)
       or its levels' left colours below the core (kept base) */
    uint64_t b = 0;
    if (round == 1) {
        const RoundState *rd = &rh->rd[1];
        if (rd->start_kind == START_OPEN) {
            const int lv = rd->start_level - 1;
            for (int i = 0; i < nc; i++) b = mix64(b, rh->grid[lv][c0 + i].bottom);
        } else {
            for (int r = 1; r < W && r <= level; r++) b = mix64(b, rh->grid[r][c0].left);
        }
    } else if (par) {
        b = par->bkey;
    }
    k.bkey = b;
    uint64_t h = mix64(rh->zob, (uint64_t)round << 8 | (uint64_t)level);
    h = mix64(h, sig);
    h = mix64(h, b);
    if (round > 1 && level < W) {       /* the previous round's end still faces this strip */
        for (int r = 0; r < W; r++) k.wkey = mix64(k.wkey, (uint64_t)rh->rd[round].wall[r]);
        h = mix64(h, k.wkey);
    }
    k.hash = h;
    bvec_push(&rh->kids, &k);
}

/* Lay node idx's levels on the cut board; the board ends in its round's frame. */
static void beam_replay(const BeamNode *log, int32_t idx) {
    int32_t chain[3 * NLV]; int n = 0;
    for (int32_t i = idx; i >= 0 && n < 3 * NLV; i = log[i].parent) chain[n++] = i;
    board_load(&RH->cut);
    int round = 1;
    for (int k = n - 1; k >= 0; k--) {
        const BeamNode *x = &log[chain[k]];
        while (round < x->round) { rotate_cw(); round++; }
        level_place(x->level, x->pid, x->spin);
    }
}

static int cmp_beam_hash(const void *a, const void *b) {
    const BeamNode *x = a, *y = b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    return (x->order > y->order) - (x->order < y->order);
}
static int cmp_beam_rank(const void *a, const void *b) {
    const BeamNode *x = a, *y = b;
    if (x->rank != y->rank) return x->rank < y->rank ? 1 : -1;
    return (x->order > y->order) - (x->order < y->order);
}
/* Boards behind the same corner together: the oracle keeps what it learned as
   long as the walls stay the same. */
static int cmp_beam_wall(const void *a, const void *b) {
    const BeamNode *x = a, *y = b;
    if (x->wkey != y->wkey) return x->wkey < y->wkey ? -1 : 1;
    return cmp_beam_rank(a, b);
}

static inline float beam_noise(uint64_t x) {
    const Rh *rh = RH;
    if (rh->beam_noise <= 0.0f) return 0.0f;
    const uint64_t h = mix64(rh->beam_seed, x);
    return rh->beam_noise * g_gumbel[(h ^ (h >> 29)) % GUMBEL_N];
}

static BeamCand *cand_room(size_t n) {
    Rh *rh = RH;
    if (n > rh->cand_cap) {
        rh->cand_cap = n + n / 2 + 1024;
        rh->cand = xrealloc(rh->cand, rh->cand_cap * sizeof(BeamCand));
    }
    return rh->cand;
}

/* A heap of candidates, best rank on top (lower j among equals): they are
   taken best first, and mostly only a few of them. */
static inline bool cand_before(const BeamCand *a, const BeamCand *b) {
    return a->rank != b->rank ? a->rank > b->rank : a->j < b->j;
}
static void cand_sift(BeamCand *c, size_t n, size_t i) {
    const BeamCand x = c[i];
    for (size_t k; (k = 2 * i + 1) < n; i = k) {
        if (k + 1 < n && cand_before(&c[k+1], &c[k])) k++;
        if (!cand_before(&c[k], &x)) break;
        c[i] = c[k];
    }
    c[i] = x;
}
static void cand_heap(BeamCand *c, size_t n) { for (size_t i = n / 2; i-- > 0; ) cand_sift(c, n, i); }
static inline BeamCand cand_pop(BeamCand *c, size_t *n) {
    const BeamCand x = c[0];
    c[0] = c[--*n];
    if (*n) cand_sift(c, *n, 0);
    return x;
}

/* The board being expanded is on the input's path (and the beam keeps it). */
static inline bool beam_at_input(void) {
    return RH->beam_own && (RH->beam_parent < 0 || RH->blog[RH->beam_parent].on_input);
}
static bool level_on_input(int level, const uint16_t pid[], const uint8_t spin[]) {
    const Rh *rh = RH;
    const int W = chain_w(), nc = level_cells();
    for (int i = 0; i < nc; i++) {
        int ar, ac; frame_to_orig(level, PUZZLE_SIDE - W + i, rh->rot_applied, &ar, &ac);
        if (rh->input_at[ar * PUZZLE_SIDE + ac] != (int16_t)pid[i] ||
            rh->input_snap.rot[pid[i]] != ((spin[i] + rh->rot_applied) & 3)) return false;
    }
    return true;
}

/* How the closure key changes when junctions of these n colours are formed; the
   last `open` are sides that face the frame instead (--no_edge). */
static inline float key_gain(const int col[], int n, int open) {
    int *S = RH->S;
    double k = 0.0;
    for (int i = 0; i < n; i++) {
        const int by = i < n - open ? 2 : 1;
        k += lf(S[col[i]] - by) - lf(S[col[i]]); S[col[i]] -= by;
    }
    for (int i = 0; i < n; i++) S[col[i]] += i < n - open ? 2 : 1;
    return (float)k;
}

/* Place a candidate, hand it on as a child, take it off again. */
static void beam_child(int round, int level, const uint16_t pid[], const uint8_t spin[],
                       uint32_t sig, float noise) {
    RH->push_noise = noise;
    const uint16_t added = level_place(level, pid, spin);
    beam_push(round, level, sig);
    level_remove(level, added);
}

/* The children of the board being expanded: the records of its next level,
   with the filters of dfs_cell(). At the end of a round, whether the next one
   can turn its corner is tested on the boards selected, not here. */
static void beam_level(int round, int level, uint32_t sig) {
    Rh *const rh = RH;
    RoundState *const rd = &rh->rd[round];
    const RhDb *const d = rh->db;
    const int W = clamp_w(rh->W), c0 = PUZZLE_SIDE - W;
    if (budget_spent()) return;
    for (int c = c0; c < PUZZLE_SIDE; c++) if (rh->has[level][c]) { offer_board(); return; }
    uint8_t bot[MAX_W]; sig_bottoms_w(W, sig, bot);
    const bool at_input = beam_at_input(), at_end = level == rd->top_level && rd->corner_tail >= 0;
    size_t n = 0;
    int w0, w1; wall_range(rd, level, &w0, &w1);
    for (int wall = w0; wall <= w1; wall++) {
        if (!color_is_inner(wall)) continue;
        const uint64_t fi = (uint64_t)INNER_IDX(wall) * d->nsig + sig;
        const Cell *cell = d->cells[fi];
        if (!cell) continue;
        const uint32_t base = d->rec_off[fi];
        int col[2 * MAX_W], nc = 0;     /* the junctions: wall, level below, inside the level */
        if (rh->has[level][c0-1]) col[nc++] = wall;
        for (int i = 0; i < W; i++) if (rh->has[level-1][c0+i]) col[nc++] = bot[i];
        BeamCand *cd = cand_room(n + cell->n);
        for (uint32_t j = 0; j < cell->n; j++) {
            rh->nodes++;
            const uint32_t succ = d->succ[base + j];
            if (succ == UINT32_MAX) continue;
            const uint8_t *p = d->pids + (size_t)(base + j) * (size_t)W;
            bool clash = false;
            for (int i = 0; i < W && !clash; i++) clash = used_test(rh->placed, p[i]);
            if (clash || (!at_end && !lz_live(rd, level + 1, succ))) continue;
            uint16_t pid[MAX_W]; uint8_t spin[MAX_W];
            if (!record_level(cell, j, wall, bot, level, pid, spin)) continue;
            for (int i = 0; i < W - 1; i++) col[nc+i] = rh_oriented(pid[i], spin[i]).right;
            BeamCand *x = &cd[n++];
            x->j = j; x->wall = (uint8_t)wall;
            x->noise = beam_noise((uint64_t)(uint32_t)rh->beam_parent << 32 | (base + j));
            x->rank = at_input && level_on_input(level, pid, spin) ? INFINITY
                                                                  : key_gain(col, nc + W - 1, o_no_edge) + x->noise;
        }
    }
    if (!n) { offer_board(); return; }
    BeamCand *cd = rh->cand;
    cand_heap(cd, n);
    for (size_t k = 0; k < rh->beam_kids && n; k++) {
        const BeamCand x = cand_pop(cd, &n);
        const uint64_t fi = (uint64_t)INNER_IDX(x.wall) * d->nsig + sig;
        uint16_t pid[MAX_W]; uint8_t spin[MAX_W];
        record_level(d->cells[fi], x.j, x.wall, bot, level, pid, spin);
        beam_child(round, level, pid, spin, d->succ[d->rec_off[fi] + x.j], x.noise);
    }
    if (n) rh->beam_dropped = true;
}

/* The open start (round 1) that the input itself has. */
static void beam_find_input_start(int round) {
    RoundState *rd = &RH->rd[round];
    const int W = chain_w(), lv = rd->start_level - 1;
    const int nc = level_cells();
    int16_t want[MAX_W];
    for (int i = 0; i < nc; i++) {
        int ar, ac; frame_to_orig(lv, PUZZLE_SIDE - W + i, RH->rot_applied, &ar, &ac);
        want[i] = RH->input_at[ar * PUZZLE_SIDE + ac];
    }
    rd->os_input = SIZE_MAX;
    for (size_t k = 0; k < rd->os_n; k++) {
        const uint8_t *p = RH->db->pids + (size_t)rd->os[k].rec * (size_t)W;
        bool same = true;
        for (int i = 0; i < nc && same; i++) same = p[i] == want[i];
        if (!same) continue;
        uint16_t pid[MAX_W]; uint8_t spin[MAX_W]; uint32_t succ;
        open_decode(rd, &rd->os[k], pid, spin, &succ, NULL);
        if (level_on_input(lv, pid, spin)) { rd->os_input = k; return; }
    }
}

/* Round 1's open start: the beam_n best records beside the core. os[] is sorted
   by key, so the scan ends where the noise cannot lift a later one any more. */
static void beam_open(int round, size_t n) {
    Rh *const rh = RH;
    RoundState *const rd = &rh->rd[round];
    const size_t want = rh->beam_n < n ? rh->beam_n : n;
    const float most = rh->beam_noise * g_gumbel[GUMBEL_N-1];
    BeamCand *cd = cand_room(want);     /* ranks negated: the worst one kept on top */
    size_t m = 0;
    bool have = !rh->beam_own || rd->os_input == SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        const float key = rd->os[i].key;
        if (m == want && -(key + most) >= cd[0].rank) break;
        BeamCand x = { 0.0f, beam_noise(i), (uint32_t)i, 0 };
        x.rank = -(key + x.noise);
        if (m < want) { cd[m++] = x; if (m == want) cand_heap(cd, m); }
        else if (x.rank < cd[0].rank) { cd[0] = x; cand_sift(cd, m, 0); }
    }
    if (m < n) rh->beam_dropped = true;
    for (size_t t = 0; t < m && !have; t++) have = cd[t].j == rd->os_input;
    for (size_t t = 0; t < m + !have; t++) {
        const BeamCand x = t < m ? cd[t] : (BeamCand){ 0.0f, 0.0f, (uint32_t)rd->os_input, 0 };
        uint16_t pid[MAX_W]; uint8_t spin[MAX_W]; uint32_t succ;
        open_decode(rd, &rd->os[x.j], pid, spin, &succ, NULL);
        beam_child(round, rd->start_level - 1, pid, spin, succ, x.noise);
    }
}

/* A round's first level at its corner: the best border chains of this board.
   Only the ones taken are tested against the oracle. */
static void beam_starts(int round, size_t n) {
    Rh *const rh = RH;
    RoundState *const rd = &rh->rd[round];
    if (rd->start_kind == START_OPEN) { beam_open(round, n); return; }
    const int W = clamp_w(rh->W), l0 = first_level(rd);
    const bool at_input = beam_at_input();
    BeamCand *cd = cand_room(n);
    int col[2 * MAX_W], nc = W, open = 0;
    col[0] = rh->grid[l0][PUZZLE_SIDE-1-W].right;
    if (o_no_edge) { nc = 2 * W - 1; open = W; }    /* the last right side and the bottoms */
    for (size_t i = 0; i < n; i++) {
        const BorderChain *b = &rd->bc[i];
        for (int k = 0; k < W - 1; k++) {
            const Oriented o = rh_oriented(b->pid[k], b->spin[k]);
            col[k+1] = o.right;
            if (o_no_edge) col[W+k] = o.bottom;
        }
        cd[i].j = (uint32_t)i; cd[i].wall = 0;
        cd[i].noise = beam_noise((uint64_t)(uint32_t)rh->beam_parent << 32 | i);
        cd[i].rank = at_input && level_on_input(l0, b->pid, b->spin) ? INFINITY
                                                                 : key_gain(col, nc, open) + cd[i].noise;
    }
    cand_heap(cd, n);
    size_t got = 0;
    while (n && got < rh->beam_kids && !budget_spent()) {
        const BeamCand x = cand_pop(cd, &n);
        const BorderChain *b = &rd->bc[x.j];
        rh->nodes++;
        if (!lz_live(rd, l0 + 1, b->sig)) continue;
        beam_child(round, l0, b->pid, b->spin, b->sig, x.noise);
        got++;
    }
    if (n) rh->beam_dropped = true;
    if (!got) offer_board();
}

/* Children of node idx (-1: the cut board) into RH->kids. */
static void beam_expand(int32_t idx) {
    Rh *const rh = RH;
    rh->beam_parent = idx;
    if (idx < 0) {
        board_load(&rh->cut);
        rh->beam_from = rh->n_placed;
        run_round(1);
        return;
    }
    const BeamNode *x = &rh->blog[idx];
    beam_replay(rh->blog, idx);
    if (strip_ready(x->round) != READY_OK) { offer_board(); return; }
    rh->beam_from = rh->n_placed;
    strip_dfs(x->round, x->level + 1, x->sig);
}

/* Merge the pool's twins (the first pushed stays, on the input if any was),
   then keep the N best and the input's node. tail >= 0: at the end of a round,
   the N best that can turn the next corner (the corner oracle of rh->tail). */
static void beam_select(BeamVec *pool, size_t N, int tail) {
    if (!pool->n) return;
    qsort(pool->v, pool->n, sizeof(BeamNode), cmp_beam_hash);
    size_t u = 0;
    for (size_t i = 0; i < pool->n; i++) {
        if (u && pool->v[u-1].hash == pool->v[i].hash) { pool->v[u-1].on_input |= pool->v[i].on_input; continue; }
        pool->v[u++] = pool->v[i];
    }
    pool->n = u;
    qsort(pool->v, pool->n, sizeof(BeamNode), cmp_beam_rank);
    size_t keep = 0, i = 0;
    for (; i < pool->n && keep < N; i++) {
        if (tail >= 0) {
            if (i % 16 == 15) RH->tick |= CHECK_EVERY - 1;      /* slow tests: read the clock */
            if (budget_spent()) break;
            if (!corner_live(tail, pool->v[i].sig)) continue;
        }
        pool->v[keep++] = pool->v[i];
    }
    if (i < pool->n) RH->beam_dropped = true;
    for (; i < pool->n && RH->beam_own; i++)
        if (pool->v[i].on_input) { pool->v[keep++] = pool->v[i]; break; }
    pool->n = keep;
}

/* Append ctx w's children of one expansion to the pool, in order. */
static void beam_take(BeamVec *pool, const BeamVec *kids, size_t from, size_t to, uint32_t *order,
                      size_t N) {
    for (size_t i = from; i < to; i++) {
        BeamNode k = kids->v[i];
        k.order = (*order)++;
        bvec_push(pool, &k);
        if (pool->n >= 4 * (N + TRIM_KIDS)) beam_select(pool, N, -1);
    }
}

/* A set of sides (a round-3 completion's hash) not searched before. */
static bool beam_new_sides(uint64_t h) {
    Rh *const rh = RH;
    h |= 1;                             /* 0 marks a free slot */
    if (2 * (rh->seen_n + 1) > rh->seen_cap) {
        uint64_t *old = rh->seen; const size_t oc = rh->seen_cap;
        rh->seen_cap = oc ? 2 * oc : 4096;
        rh->seen = calloc(rh->seen_cap, sizeof(uint64_t));
        if (!rh->seen) fatal("out of memory (--trim)");
        rh->seen_n = 0;
        for (size_t i = 0; i < oc; i++) if (old[i]) beam_new_sides(old[i]);
        free(old);
    }
    size_t i = (h ^ h >> 31) & (rh->seen_cap - 1);
    for (; rh->seen[i]; i = (i + 1) & (rh->seen_cap - 1)) if (rh->seen[i] == h) return false;
    rh->seen[i] = h; rh->seen_n++;
    return true;
}

/* A worker's counters into the master's. */
static void beam_merge_ctx(Rh *m, const Rh *w) {
    uint64_t dn = w->nodes - w->nodes_flushed;
    #pragma omp atomic
    g_nodes_all += dn;
    #pragma omp critical(split_merge)
    {
        m->nodes += w->nodes; m->nodes_flushed += w->nodes;
        for (int r = 0; r < NRD; r++) { m->ct.strips[r] += w->ct.strips[r]; m->ct.done[r] += w->ct.done[r]; }
        m->beam_dropped |= w->beam_dropped;
    }
}

/* What one beam did, for the [trim] line. */
typedef struct {
    size_t completions;                 /* new round-3 completions handed to round 4 */
    uint64_t children;                  /* boards pushed over all layers */
    int round, level;                   /* the deepest layer kept */
} BeamSum;

/* One beam of width N from the cut board (saved in m->cut). own: it keeps the
   input's path. noise, seed: see beam_noise(). */
static BeamSum beam_run(size_t N, bool own, float noise, uint64_t seed) {
    Rh *const m = RH;
    const size_t corner_n = N / TRIM_CORNER > TRIM_CORNER_MIN ? N / TRIM_CORNER :
                            N < TRIM_CORNER_MIN ? N : TRIM_CORNER_MIN;
    const int W = chain_w(), hi = PUZZLE_SIDE - 1 - W;
    BeamSum sum = { 0, 0, 1, W };
    BeamVec log = { NULL, 0, 0 }, pool = { NULL, 0, 0 };
    m->beam_on = true;
    m->beam_n = N; m->beam_own = own; m->beam_noise = noise; m->beam_seed = seed;
    m->beam_kids = TRIM_KIDS * N;
    m->blog = NULL;
    m->kids.n = 0;
    beam_expand(-1);
    uint32_t order = 0;
    beam_take(&pool, &m->kids, 0, m->kids.n, &order, N);
    sum.children = m->kids.n;
    const bool split = g_split && g_nthreads > 1;
    for (;;) {
        const int pr = pool.n ? pool.v[0].round : 3, pl = pool.n ? pool.v[0].level : 0;
        const bool corner = pr < 3 && pl == hi;
        beam_select(&pool, corner ? corner_n : N, corner && !o_no_edge ? pr - 1 : -1);
        if (pr > 1 && pl < W && pool.n) qsort(pool.v, pool.n, sizeof(BeamNode), cmp_beam_wall);
        const size_t l0 = log.n;
        for (size_t i = 0; i < pool.n; i++) bvec_push(&log, &pool.v[i]);
        const size_t l1 = log.n;
        m->beam_kids = l1 > l0 && l1 - l0 < N ? TRIM_KIDS * ((N + (l1 - l0) - 1) / (l1 - l0)) : TRIM_KIDS;
        pool.n = 0; order = 0;
        if (l1 == l0) break;
        sum.round = log.v[l0].round; sum.level = log.v[l0].level;
        if (m->stop_now) {
            /* out of time: the deepest layer reached is the result, best keys first */
            m->beam_on = false;
            for (size_t i = l0; i < l1 && i < l0 + g_tie_pool; i++) { beam_replay(log.v, (int32_t)i); offer_board(); }
            break;
        }
        const bool final = log.v[l0].round == 3 && log.v[l0].level == hi;
        m->blog = log.v;
        if (final) {
            /* round 4 from every new round-3 completion, best rank first */
            m->beam_on = false;
            size_t *todo = xmalloc((l1 - l0) * sizeof *todo), nt = 0;
            for (size_t i = l0; i < l1; i++) if (beam_new_sides(log.v[i].hash)) todo[nt++] = i;
            sum.completions = nt;
            if (!split) {
                for (size_t t = 0; t < nt && !budget_spent(); t++) { beam_replay(log.v, (int32_t)todo[t]); strip_done(3); }
            } else {
                #pragma omp parallel num_threads(g_nthreads)
                {
                    Rh *w = g_wctx[omp_get_thread_num()];
                    ctx_fork(w, m, 1);
                    RH = w;
                    #pragma omp for schedule(dynamic, 1)
                    for (size_t t = 0; t < nt; t++) {
                        if (w->stop_now) continue;
                        beam_replay(log.v, (int32_t)todo[t]);
                        strip_done(3);
                    }
                    beam_merge_ctx(m, w);
                    RH = NULL;
                }
                RH = m;
            }
            free(todo);
            break;
        }
        if (!split) {
            for (size_t i = l0; i < l1 && !m->stop_now; i++) {
                m->kids.n = 0;
                beam_expand((int32_t)i);
                beam_take(&pool, &m->kids, 0, m->kids.n, &order, N);
                sum.children += m->kids.n;
            }
        } else {
            /* a chunk of nodes at a time over the workers, each node's children
               kept in place, then taken in node order */
            const size_t chunk = (size_t)g_nthreads * 64;
            size_t *at = xmalloc(chunk * sizeof *at), *cnt = xmalloc(chunk * sizeof *cnt);
            int *who = xmalloc(chunk * sizeof *who);
            for (size_t c0 = l0; c0 < l1 && !m->stop_now; c0 += chunk) {
                const size_t c1 = c0 + chunk < l1 ? c0 + chunk : l1;
                #pragma omp parallel num_threads(g_nthreads)
                {
                    Rh *w = g_wctx[omp_get_thread_num()];
                    ctx_fork(w, m, 1);
                    w->beam_on = true;
                    RH = w;
                    #pragma omp for schedule(dynamic, 1)
                    for (size_t i = c0; i < c1; i++) {
                        const size_t k0 = w->kids.n;
                        if (!w->stop_now) beam_expand((int32_t)i);
                        at[i - c0] = k0; cnt[i - c0] = w->kids.n - k0; who[i - c0] = omp_get_thread_num();
                    }
                    beam_merge_ctx(m, w);
                    RH = NULL;
                }
                RH = m;
                if (m->sh->stop) m->stop_now = true;
                for (size_t i = c0; i < c1; i++) {
                    const BeamVec *kv = &g_wctx[who[i - c0]]->kids;
                    beam_take(&pool, kv, at[i - c0], at[i - c0] + cnt[i - c0], &order, N);
                    sum.children += cnt[i - c0];
                }
            }
            free(at); free(cnt); free(who);
        }
    }
    m->beam_on = false;
    m->blog = NULL;
    if (m->sh->stop) m->stop_now = true;
    free(log.v); free(pool.v);
    return sum;
}

static const char *const k_trim_stop[4] = { "no new sides", "exact", "complete", "time" };

/* --trim: one beam of width o_trim, or (bare --trim) a first beam with the
   input's own path and then sampling beams, until the time is over, round 4
   completes, the first beam was exact (it dropped nothing), or TRIM_DRY beams
   in a row complete no new sides: then time does not help this board. */
static void trim_run(void) {
    Rh *const m = RH;
    RhShared *const sh = m->sh;
    const bool sample = o_trim == TRIM_AUTO;
    const uint64_t seed = mix64(core_hash(), 0x7121);
    board_save(&m->cut);
    m->trim_beams = m->trim_best = 0; m->trim_sides = 0; m->trim_stop = -1;
    if (m->seen) memset(m->seen, 0, m->seen_cap * sizeof(uint64_t));
    m->seen_n = 0;
    for (int dry = 0; m->trim_stop < 0; ) {
        const uint32_t b = ++m->trim_beams;
        const uint32_t N = !sample ? o_trim : b == 1 ? TRIM_QUICK : TRIM_WIDTH;
        const int before = sh->best_depth;
        const double t0 = omp_get_wtime();
        m->beam_dropped = false;
        const BeamSum s = beam_run(N, b == 1, b == 1 ? 0.0f : TRIM_NOISE, mix64(seed, b));
        const bool deeper = sh->best_depth > before;
        m->trim_sides += s.completions;
        if (deeper) m->trim_best = b;
        dry = b > 1 && !s.completions ? dry + 1 : 0;
        m->trim_stop = m->stop_now ? 3 : m->ct.done[4] ? 2 : !m->beam_dropped ? 1 : dry >= TRIM_DRY ? 0 : -1;
        if (g_verbose && (!sample || deeper || m->trim_stop >= 0)) {
            char c[32], at[48];
            if (s.round == 3 && s.level == PUZZLE_SIDE - 1 - chain_w())
                snprintf(at, sizeof at, "completions=%zu", s.completions);
            else snprintf(at, sizeof at, "died_at=round%d/level%d", s.round, s.level);
            printf("[trim] line=%u beam=%u N=%u %s children=%s pieces=%d%s sec=%.1f", m->line_id, b, N, at,
                   fmt_cnt(c, sizeof c, s.children), sh->best_depth, deeper ? "" : " (no gain)",
                   omp_get_wtime() - t0);
            if (sample && m->trim_stop >= 0) printf(" stop=\"%s\"", k_trim_stop[m->trim_stop]);
            printf("\n");
        }
        if (!sample) break;
    }
    board_load(&m->cut);
}

/* -- Greedy break fill (--breaks) ------------------------------------------ */
/* No backtracking. Choose the cell with the cheapest available placement,
   breaking ties by the fewest equal-cost choices. */

static bool fits_frame(int pid, int spin, int r, int c) {
    Oriented o = rh_oriented((uint16_t)pid, (uint8_t)spin);
    return (o.top    == 0) == (r == PUZZLE_SIDE-1) &&
           (o.bottom == 0) == (r == 0) &&
           (o.left   == 0) == (c == 0) &&
           (o.right  == 0) == (c == PUZZLE_SIDE-1);
}

static int placement_cost(const Oriented *o, int r, int c) {
    int cost = 0;
    if (c+1 < PUZZLE_SIDE && RH->has[r][c+1] && o->right  != RH->grid[r][c+1].left)   cost++;
    if (c   > 0           && RH->has[r][c-1] && o->left   != RH->grid[r][c-1].right)  cost++;
    if (r+1 < PUZZLE_SIDE && RH->has[r+1][c] && o->top    != RH->grid[r+1][c].bottom) cost++;
    if (r   > 0           && RH->has[r-1][c] && o->bottom != RH->grid[r-1][c].top)    cost++;
    return cost;
}

/* Fill every empty cell in place and return the breaks it cost; it always runs
   to completion, so the caller can report how many a board needs. */
static int greedy_fill(void) {
    int spent = 0;
    for (;;) {
        int best_r = -1, best_c = -1, best_pid = -1, best_spin = 0;
        int best_cost = 5, best_ways = 0;
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int c = 0; c < PUZZLE_SIDE; c++) {
                if (RH->has[r][c] || (o_no_edge && on_frame(r, c))) continue;
                int need = (r == 0) + (r == PUZZLE_SIDE-1) + (c == 0) + (c == PUZZLE_SIDE-1);
                int cell_cost = 5, ways = 0, pid_at = -1, spin_at = 0;
                int clue_spin = 0;
                const ClueCell *want_clue = rh_clue_at_frame(r, c, &clue_spin);
                for (int pid = 0; pid < NUM_PIECES; pid++) {
                    if (used_test(RH->placed, (uint16_t)pid)) continue;
                    if (rh_zero_count(pid) != need) continue;
                    if (want_clue ? (pid != want_clue->piece) : rh_is_clue_piece((uint16_t)pid))
                        continue;
                    for (int spin = 0; spin < 4; spin++) {
                        if (want_clue && spin != clue_spin) continue;
                        if (!fits_frame(pid, spin, r, c)) continue;
                        Oriented o = rh_oriented((uint16_t)pid, (uint8_t)spin);
                        int cost = placement_cost(&o, r, c);
                        if (cost < cell_cost) {
                            cell_cost = cost; ways = 1; pid_at = pid; spin_at = spin;
                        } else if (cost == cell_cost) ways++;
                    }
                }
                if (pid_at < 0) continue;
                if (cell_cost < best_cost || (cell_cost == best_cost && ways < best_ways)) {
                    best_cost = cell_cost; best_ways = ways;
                    best_r = r; best_c = c; best_pid = pid_at; best_spin = spin_at;
                }
            }
        if (best_r < 0) return spent;
        RH->grid[best_r][best_c] = rh_oriented((uint16_t)best_pid, (uint8_t)best_spin);
        RH->has[best_r][best_c] = true;
        take_piece((uint16_t)best_pid);
        spent += best_cost;
    }
}

/* Load a snapshot back onto the grid with no frame turn. */
static void restore_snap(const Snap *s) {
    memset(RH->has, 0, sizeof RH->has);
    memset(RH->order, 0, sizeof RH->order);
    memset(RH->placed, 0, sizeof RH->placed);
    RH->n_placed = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (s->pos[pid] == 999) continue;
        int r = s->pos[pid]/PUZZLE_SIDE, c = s->pos[pid]%PUZZLE_SIDE;
        RH->grid[r][c] = rh_oriented((uint16_t)pid, (uint8_t)s->rot[pid]);
        RH->has[r][c] = true;
        RH->order[r][c] = s->order[pid];
        used_set(RH->placed, (uint16_t)pid);
        RH->n_placed++;
    }
    for (int c = 0; c < NUM_COLORS_TOTAL; c++) RH->avail[c] = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (used_test(RH->placed, (uint16_t)pid)) continue;
        int e[4] = { g_seed_top[pid], g_seed_right[pid], g_seed_bottom[pid], g_seed_left[pid] };
        for (int k = 0; k < 4; k++) if (color_is_inner(e[k])) RH->avail[e[k]]++;
    }
    RH->rot_applied = 0;
}

/* -- Input ----------------------------------------------------------------- */

static char *trim_field(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

static bool parse_int_field(char *s, int *out) {
    s = trim_field(s);
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    while (end && (*end == ' ' || *end == '\t')) end++;
    if (errno || end == s || !end || *end || v < INT_MIN || v > INT_MAX) return false;
    *out = (int)v;
    return true;
}

static bool parse_fields(char *s, char id_out[96], int pos[NUM_PIECES], int rot[NUM_PIECES]) {
    size_t nf = 0, cap = 520;
    char **field = xmalloc(cap * sizeof(*field));
    char *p = s, *tok;
    while ((tok = strsep(&p, ",")) != NULL) {
        if (nf == cap) { cap *= 2; field = xrealloc(field, cap * sizeof(*field)); }
        field[nf++] = tok;
    }
    if (nf < 1u + 2u*NUM_PIECES) { free(field); return false; }
    snprintf(id_out, 96, "%s", trim_field(field[0]));
    size_t first = nf - 2u*NUM_PIECES;
    bool ok = true;
    for (int k = 0; k < 2*NUM_PIECES && ok; k++) {
        int v = 0;
        ok = parse_int_field(field[first + (size_t)k], &v);
        if (!ok) break;
        if (k < NUM_PIECES) pos[k] = v; else rot[k-NUM_PIECES] = v;
    }
    free(field);
    return ok;
}

/* Core dedup: two inputs agreeing on the retained core seed an identical search,
   whatever they do outside it. Hashed after the cut and the rotation. */
typedef struct { uint64_t key; uint32_t line; } DupSlot;
static DupSlot *g_dup = NULL; static size_t g_dup_sz = 0, g_dup_n = 0;

/* Insert; returns the earlier line holding the same key, or UINT32_MAX. */
static uint32_t dup_insert(uint64_t key, uint32_t line) {
    if (!key) key = 1;
    if (g_dup_n*2 >= g_dup_sz) {
        size_t ns = g_dup_sz ? g_dup_sz*2 : 4096;
        DupSlot *nt = calloc(ns, sizeof(DupSlot));
        if (!nt) fatal("out of memory (dedup table)");
        for (size_t i = 0; i < g_dup_sz; i++) {
            if (!g_dup[i].key) continue;
            size_t h = (size_t)(g_dup[i].key*0x9E3779B97F4A7C15ULL) & (ns-1);
            while (nt[h].key) h = (h+1) & (ns-1);
            nt[h] = g_dup[i];
        }
        free(g_dup); g_dup = nt; g_dup_sz = ns;
    }
    size_t h = (size_t)(key*0x9E3779B97F4A7C15ULL) & (g_dup_sz-1);
    while (g_dup[h].key) {
        if (g_dup[h].key == key) return g_dup[h].line;
        h = (h+1) & (g_dup_sz-1);
    }
    g_dup[h].key = key; g_dup[h].line = line; g_dup_n++;
    return UINT32_MAX;
}

static uint64_t core_hash(void) {
    uint64_t fp = 14695981039346656037ULL;
    const uint64_t prime = 1099511628211ULL;
    fp ^= (uint64_t)RH->W; fp *= prime;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            uint32_t v = RH->has[r][c] ? (uint32_t)RH->grid[r][c].piece_id*4u + RH->grid[r][c].rotation : 0xFFFFu;
            fp ^= v; fp *= prime;
        }
    return fp;
}

/* Cells retained before the spiral starts, in frame coordinates. Rounds 1..3
   keep the nested core; 4 rounds keep the centred core, plus the base (frame
   row 0, columns 16-W..15) under --keep_base. */
static bool cell_kept(int r, int c, int W) {
    if (o_no_edge && on_frame(r, c)) return false;
    if (RH->rounds == 4) {
        int hi = PUZZLE_SIDE - 1 - W;
        if (RH->base_ok && r == 0 && c > hi) return true;
        return r >= W && r <= hi && c >= W && c <= hi;
    }
    bool keep = c <= PUZZLE_SIDE-1-W;
    if (RH->rounds >= 2) keep = keep && r <= PUZZLE_SIDE-1-W;
    if (RH->rounds >= 3) keep = keep && c >= W;
    return keep;
}

static void turn_cell_cw(int r, int c, int turns, int *R, int *C) {
    turns &= 3;
    while (turns--) { int nr = PUZZLE_SIDE - 1 - c; c = r; r = nr; }
    *R = r; *C = c;
}

/* Position of an initial-frame cell on the FINAL side: -1 outside the final
   strip, 0 in the half searched by this pass, 1 in the half --hold_band keeps. */
static int hold_half(int r, int c, int W) {
    if (RH->rounds == 4 || cell_kept(r, c, W)) return -1;
    int R, C;
    turn_cell_cw(r, c, RH->rounds-1, &R, &C);
    if (C < PUZZLE_SIDE-W) return -1;
    return R >= HOLD_SPLIT ? 1 : 0;
}

/* Describe the kept region on the user's board, for refusal messages. */
static void kept_text(int W, char *out, size_t n) {
    int r0 = PUZZLE_SIDE, r1 = -1, c0 = PUZZLE_SIDE, c1 = -1;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!cell_kept(r, c, W)) continue;
            int ar, ac; frame_to_input(r, c, RH->rot_applied, &ar, &ac);
            if (ar < r0) r0 = ar;
            if (ar > r1) r1 = ar;
            if (ac < c0) c0 = ac;
            if (ac > c1) c1 = ac;
        }
    snprintf(out, n, "rows %d..%d x cols %d..%d", r0, r1, c0, c1);
}

static bool piece_seats(const Oriented *o, int r, int c) {
    bool fb = r==0, ft = r==PUZZLE_SIDE-1, fl = c==0, fr = c==PUZZLE_SIDE-1;
    return rh_zero_count(o->piece_id) == (fb+ft+fl+fr) &&
           (!fb || o->bottom == 0) && (!ft || o->top == 0) &&
           (!fl || o->left == 0) && (!fr || o->right == 0);
}

/* The retained shape must be complete, legally seated and internally matched. */
static bool core_usable(int W, char *why, size_t nwhy) {
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!cell_kept(r, c, W)) continue;
            int ar, ac; frame_to_input(r, c, RH->rot_applied, &ar, &ac);
            if (!RH->has[r][c]) {
                if (why) snprintf(why, nwhy, "kept cell (%d,%d) is empty", ar, ac);
                return false;
            }
            const Oriented *o = &RH->grid[r][c];
            if (!piece_seats(o, r, c)) {
                if (why) snprintf(why, nwhy, "piece %u does not fit kept cell (%d,%d)",
                                  o->piece_id, ar, ac);
                return false;
            }
            int nr = -1, nc = -1;
            if (c+1 < PUZZLE_SIDE && cell_kept(r,c+1,W) && RH->has[r][c+1] &&
                o->right != RH->grid[r][c+1].left) { nr=r; nc=c+1; }
            else if (r+1 < PUZZLE_SIDE && cell_kept(r+1,c,W) && RH->has[r+1][c] &&
                     o->top != RH->grid[r+1][c].bottom) { nr=r+1; nc=c; }
            if (nr >= 0) {
                if (why) {
                    int br, bc; frame_to_input(nr,nc,RH->rot_applied,&br,&bc);
                    snprintf(why, nwhy, "break in kept shape at (%d,%d)-(%d,%d)", ar,ac,br,bc);
                }
                return false;
            }
        }
    return true;
}

static bool retained_for_hold_check(int r, int c, int W) {
    return cell_kept(r,c,W) || RH->hold_mask[r][c];
}

/* Select and validate the held cells of the final side (rounds 1..3): the
   occupied cells of its far half; the seam is intentionally open. */
static void hold_band_prepare(void) {
    Rh *rh = RH;
    memset(rh->hold_mask, 0, sizeof rh->hold_mask);
    memset(rh->hold_expected, 0, sizeof rh->hold_expected);
    rh->hold_active = false; rh->hold_kept = 0;
    rh->hold_near_occupied = 0;
    rh->hold_report = rh->hold_band ? HOLD_REPORT_EMPTY : HOLD_REPORT_OFF;
    rh->hold_reason[0] = '\0';
    if (!rh->hold_band) return;
    const char *fs = side_text(g_reverse, rh->rotate, rh->rounds);

    int hr0=PUZZLE_SIDE, hr1=-1, hc0=PUZZLE_SIDE, hc1=-1;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            int half = hold_half(r,c,rh->W);
            if (half == 0 && rh->has[r][c]) rh->hold_near_occupied++;
            if (half == 1 && rh->has[r][c]) {
                rh->hold_mask[r][c] = true;
                rh->hold_kept++;
                uint16_t pid = rh->grid[r][c].piece_id;
                int ar, ac;
                frame_to_orig(r,c,rh->rot_applied,&ar,&ac);
                rh->hold_expected[pid] = true;
                rh->hold_expected_pos[pid] = ar*PUZZLE_SIDE + ac;
                rh->hold_expected_rot[pid] = (uint8_t)((rh->grid[r][c].rotation + rh->rot_applied) & 3);
                int ir, ic;
                frame_to_input(r,c,rh->rot_applied,&ir,&ic);
                if (ir < hr0) hr0 = ir;
                if (ir > hr1) hr1 = ir;
                if (ic < hc0) hc0 = ic;
                if (ic > hc1) hc1 = ic;
            }
        }
    if (!rh->hold_kept) {
        snprintf(rh->hold_reason, sizeof rh->hold_reason, "no pieces in the far half of %s", fs);
        if (g_verbose)
            printf("[hold] line=%u status=EMPTY side=%s near_half_occupied=%d\n",
                   rh->line_id, fs, rh->hold_near_occupied);
        return;
    }

    int bad_r=-1, bad_c=-1; const char *why=NULL;
    for (int r=0; r<PUZZLE_SIDE && !why; r++)
        for (int c=0; c<PUZZLE_SIDE && !why; c++) {
            if (!rh->hold_mask[r][c]) continue;
            if (!piece_seats(&rh->grid[r][c],r,c)) { why="illegal seating"; bad_r=r; bad_c=c; }
        }
    for (int r=0; r<PUZZLE_SIDE && !why; r++)
        for (int c=0; c<PUZZLE_SIDE && !why; c++) {
            if (!retained_for_hold_check(r,c,rh->W)) continue;
            const Oriented *o=&rh->grid[r][c];
            if (c+1<PUZZLE_SIDE && retained_for_hold_check(r,c+1,rh->W) &&
                (rh->hold_mask[r][c] || rh->hold_mask[r][c+1]) &&
                o->right!=rh->grid[r][c+1].left) {
                why="retained break"; bad_r=r; bad_c=c;
            } else if (r+1<PUZZLE_SIDE && retained_for_hold_check(r+1,c,rh->W) &&
                       (rh->hold_mask[r][c] || rh->hold_mask[r+1][c]) &&
                       o->top!=rh->grid[r+1][c].bottom) {
                why="retained break"; bad_r=r; bad_c=c;
            }
        }
    if (why) {
        int ar,ac; frame_to_input(bad_r,bad_c,rh->rot_applied,&ar,&ac);
        rh->hold_report = HOLD_REPORT_FALLBACK;
        snprintf(rh->hold_reason, sizeof rh->hold_reason, "%s at %d,%d", why, ar, ac);
        if (g_verbose)
            printf("[hold] line=%u status=FALLBACK side=%s reason=\"%s\"\n",
                   rh->line_id, fs, rh->hold_reason);
        memset(rh->hold_mask,0,sizeof rh->hold_mask);
        memset(rh->hold_expected,0,sizeof rh->hold_expected);
        rh->hold_kept=0;
        return;
    }
    rh->hold_active = true;
    rh->hold_report = HOLD_REPORT_ACTIVE;
    if (g_verbose)
        printf("[hold] line=%u status=ACTIVE side=%s kept=%d box=%d..%d,%d..%d "
               "near_half_occupied=%d seam=open\n",
               rh->line_id, fs, rh->hold_kept, hr0,hr1,hc0,hc1,rh->hold_near_occupied);
}

/* Load one board into the frame under this context's configuration, apply the
   rotation, choose the strip width and free everything outside the core.
   On failure RH->board_reason says why, in a sentence. */
static bool load_and_cut(uint32_t line, const char *input_id,
                         const int pos_in[NUM_PIECES], const int rot_in[NUM_PIECES], int forced_W) {
    Rh *rh = RH;
    int pos[NUM_PIECES], rot[NUM_PIECES];
    rh->board_reason[0] = '\0';
    rh->hold_report = rh->hold_band ? HOLD_REPORT_EMPTY : HOLD_REPORT_OFF;
    rh->hold_reason[0] = '\0';
    rh->hold_active = false; rh->hold_kept = 0;
    memset(rh->hold_mask, 0, sizeof rh->hold_mask);
    rh->line_id = line;
    memcpy(pos, pos_in, sizeof pos);
    memcpy(rot, rot_in, sizeof rot);
    snprintf(rh->in_id, sizeof rh->in_id, "%s", input_id && input_id[0] ? input_id : "");
    if (!rh->in_id[0]) snprintf(rh->in_id, sizeof rh->in_id, "p%u", line);

    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (pos[pid] == 999) continue;
        if (pos[pid] < 0 || pos[pid] >= NUM_PIECES || rot[pid] < 0 || rot[pid] > 3) {
            snprintf(rh->board_reason, sizeof rh->board_reason,
                     "not a board: piece %d has cell %d and spin %d", pid, pos[pid], rot[pid]);
            return false;
        }
    }
    if (g_reverse) mirror_line(pos, rot);
    rh->input_snap.placed = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        rh->input_snap.pos[pid] = pos[pid];
        rh->input_snap.rot[pid] = rot[pid];
        rh->input_snap.order[pid] = 0;
        if (pos[pid] != 999) rh->input_snap.placed++;
    }
    rh->input_placed = rh->input_snap.placed;

    rh->clue_orient = g_clue_mask ? rh_clue_orient_of(pos, rot) : -1;
    if (g_clue_mask && rh->clue_orient < 0) {
        snprintf(rh->board_reason, sizeof rh->board_reason,
                 "the board carries none of the clue pieces the clue flags require");
        return false;
    }

    memset(rh->has, 0, sizeof rh->has);
    memset(rh->order, 0, sizeof rh->order);
    memset(rh->placed, 0, sizeof rh->placed);
    rh->rot_applied = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (pos[pid] == 999) continue;
        int r = pos[pid]/PUZZLE_SIDE, c = pos[pid]%PUZZLE_SIDE;
        if (rh->has[r][c]) {
            int ur = r, uc = g_reverse ? PUZZLE_SIDE-1-c : c;
            snprintf(rh->board_reason, sizeof rh->board_reason,
                     "not a board: two pieces on cell (%d,%d)", ur, uc);
            return false;
        }
        rh->grid[r][c] = rh_oriented((uint16_t)pid, (uint8_t)rot[pid]);
        rh->has[r][c] = true;
    }

    for (int i = 0; i < (rh->rotate & 3); i++) rotate_cw();
    rh->rot_applied = rh->rotate & 3;

    /* Width. An explicit --strip_width is validated as given; 0 takes the
       narrowest usable one, which keeps the most proven structure. */
    char why[160] = "", kept[160];
    rh->base_ok = false;
    if (forced_W) {
        rh->W = forced_W;
        if (!core_usable(rh->W, why, sizeof why)) {
            kept_text(rh->W, kept, sizeof kept);
            snprintf(rh->board_reason, sizeof rh->board_reason,
                     "%s. With --rounds %d, W=%d this spiral keeps %s, which must be complete "
                     "and break-free", why, rh->rounds, rh->W, kept);
            return false;
        }
    } else {
        int chosen = 0;
        for (int W = 2; W <= MAX_W && !chosen; W++)
            if (core_usable(W, NULL, 0)) chosen = W;
        if (!chosen) {
            core_usable(2, why, sizeof why);
            kept_text(2, kept, sizeof kept);
            snprintf(rh->board_reason, sizeof rh->board_reason,
                     "no strip width 2..%d keeps a complete, break-free region; even W=2 "
                     "(keeps %s) fails: %s", MAX_W, kept, why);
            return false;
        }
        rh->W = chosen;
    }

    /* --keep_base: the W pieces at the bottom of round 1's strip, when they
       are all there, seated and matched among themselves. */
    if (o_keep_base && rh->rounds == 4) {
        bool ok = true;
        for (int c = PUZZLE_SIDE - rh->W; c < PUZZLE_SIDE && ok; c++) {
            ok = rh->has[0][c] && piece_seats(&rh->grid[0][c], 0, c);
            if (ok && c + 1 < PUZZLE_SIDE) ok = rh->has[0][c+1] && rh->grid[0][c].right == rh->grid[0][c+1].left;
        }
        rh->base_ok = ok;
    }

    hold_band_prepare();

    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (cell_kept(r, c, rh->W) || rh->hold_mask[r][c]) continue;
            rh->has[r][c] = false;
            rh->order[r][c] = 0;
        }

    /* A clue whose cell survives the cut is never re-placed, so a wrong one
       there is wrong for good. */
    for (int k = 0; k < CLUE_N && g_clue_mask; k++) {
        if (!clue_on(k)) continue;
        const ClueCell *cc = &g_rh_clue[rh->clue_orient][k];
        int R, C, S;
        orig_to_frame(cc->row, cc->col, cc->spin, rh->rot_applied, &R, &C, &S);
        if (!rh->has[R][C]) continue;
        if (rh->grid[R][C].piece_id != cc->piece || rh->grid[R][C].rotation != (uint8_t)S) {
            const ClueCell *say = &g_clue[rh->clue_orient][k];
            snprintf(rh->board_reason, sizeof rh->board_reason,
                     "clue %d does not hold in the kept region: cell (%d,%d) should hold "
                     "piece %u, holds %u", k, say->row, say->col, cc->piece, rh->grid[R][C].piece_id);
            return false;
        }
    }

    const int cr[4] = {0,0,PUZZLE_SIDE-1,PUZZLE_SIDE-1};
    const int cc[4] = {0,PUZZLE_SIDE-1,0,PUZZLE_SIDE-1};
    for (int k = 0; k < 4; k++) {
        int ir, ic; frame_to_input(cr[k],cc[k],rh->rot_applied,&ir,&ic);
        int role = (ir == 0 ? 0 : 2) + (ic == 0 ? 0 : 1);
        if (g_pin_corner[role] >= 0 && rh->has[cr[k]][cc[k]] &&
            rh->grid[cr[k]][cc[k]].piece_id != (uint16_t)g_pin_corner[role]) {
            snprintf(rh->board_reason, sizeof rh->board_reason,
                     "--%s %d conflicts with the kept corner, which holds piece %u",
                     k_corner_name[role], g_pin_corner[role], rh->grid[cr[k]][cc[k]].piece_id);
            return false;
        }
    }

    rh->n_placed = 0;
    memset(rh->placed, 0, sizeof rh->placed);
    for (int c = 0; c < NUM_COLORS_TOTAL; c++) rh->avail[c] = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++)
            if (rh->has[r][c]) { used_set(rh->placed, rh->grid[r][c].piece_id); rh->n_placed++; }
    memcpy(rh->base_used, rh->placed, sizeof rh->base_used);
    /* round 4 lifts the base: its pieces count as free for the database and
       the closure seed */
    rh->lift = rh->base_ok && !o_one_end && g_stop_level < 0;
    if (rh->lift)
        for (int c = PUZZLE_SIDE - rh->W; c < PUZZLE_SIDE; c++) used_clear(rh->base_used, rh->grid[0][c].piece_id);
    rh->base_kept = rh->n_placed;
    for (int pid = 0; pid < NUM_PIECES; pid++) {
        if (used_test(rh->placed, (uint16_t)pid)) continue;
        int e[4] = { g_seed_top[pid], g_seed_right[pid], g_seed_bottom[pid], g_seed_left[pid] };
        for (int k = 0; k < 4; k++) if (color_is_inner(e[k])) rh->avail[e[k]]++;
    }
    if (NUM_PIECES - rh->n_placed < rh->W) {
        snprintf(rh->board_reason, sizeof rh->board_reason,
                 "fewer than W=%d cells are free after the cut", rh->W);
        return false;
    }
    rh->track_S = rh->rounds == 4;
    if (rh->track_S) s_init();
    rh->zob = 0;
    for (int pid = 0; pid < NUM_PIECES; pid++) if (used_test(rh->placed, (uint16_t)pid)) rh->zob ^= g_zob[pid];
    for (int c = 0; c < NUM_PIECES; c++) rh->input_at[c] = -1;
    for (int pid = 0; pid < NUM_PIECES; pid++)
        if (rh->input_snap.pos[pid] != 999) rh->input_at[rh->input_snap.pos[pid]] = (int16_t)pid;
    return true;
}

/* -- Boards in the user's orientation --------------------------------------- */

static uint8_t g_seed0[4][NUM_PIECES];  /* top right bottom left, as loaded */

static void seed_save(void) {
    for (int p = 0; p < NUM_PIECES; p++) {
        g_seed0[0][p] = (uint8_t)g_seed_top[p];    g_seed0[1][p] = (uint8_t)g_seed_right[p];
        g_seed0[2][p] = (uint8_t)g_seed_bottom[p]; g_seed0[3][p] = (uint8_t)g_seed_left[p];
    }
}

/* Matched junctions out of 480 and mismatched ones, placed-placed pairs only. */
static void score_user(UBoard *u) {
    uint8_t col[NUM_PIECES][4]; bool has[NUM_PIECES];
    memset(has, 0, sizeof has);
    u->placed = 0;
    for (int p = 0; p < NUM_PIECES; p++) {
        if (u->pos[p] == 999) continue;
        int cell = u->pos[p];
        for (int d = 0; d < 4; d++) col[cell][d] = g_seed0[(d + u->rot[p]) & 3][p];
        has[cell] = true;
        u->placed++;
    }
    u->score = 0; u->breaks = 0; u->inner = 0;
    for (int cell = 0; cell < NUM_PIECES; cell++) {
        int r = cell / PUZZLE_SIDE, c = cell % PUZZLE_SIDE;
        if (!has[cell]) continue;
        if (!on_frame(r, c)) {
            if (c+2 < PUZZLE_SIDE && has[cell+1])           u->inner += col[cell][1] == col[cell+1][3];
            if (r+2 < PUZZLE_SIDE && has[cell+PUZZLE_SIDE]) u->inner += col[cell][0] == col[cell+PUZZLE_SIDE][2];
        }
        if (c+1 < PUZZLE_SIDE && has[cell+1])
            (col[cell][1] == col[cell+1][3]) ? u->score++ : u->breaks++;
        if (r+1 < PUZZLE_SIDE && has[cell+PUZZLE_SIDE])
            (col[cell][0] == col[cell+PUZZLE_SIDE][2]) ? u->score++ : u->breaks++;
    }
}

static void snap_to_user(const Snap *s, UBoard *u) {
    int pos[NUM_PIECES], rot[NUM_PIECES];
    memcpy(pos, s->pos, sizeof pos); memcpy(rot, s->rot, sizeof rot);
    if (g_reverse) mirror_line(pos, rot);
    for (int p = 0; p < NUM_PIECES; p++) { u->pos[p] = (int16_t)pos[p]; u->rot[p] = (uint8_t)rot[p]; }
    score_user(u);
}

static void ub_arrays(const UBoard *u, int pos[NUM_PIECES], int rot[NUM_PIECES]) {
    for (int p = 0; p < NUM_PIECES; p++) { pos[p] = u->pos[p]; rot[p] = u->rot[p]; }
}

/* --hold_band is an immutability promise: a held piece that moved is a bug. */
static void verify_hold(const Snap *s) {
    if (!RH->hold_active) return;
    for (int p = 0; p < NUM_PIECES; p++) {
        if (!RH->hold_expected[p]) continue;
        if (s->pos[p] == RH->hold_expected_pos[p] && s->rot[p] == (int)RH->hold_expected_rot[p]) continue;
        fatal("--hold_band invariant failed for piece %d: expected cell=%d spin=%u, found cell=%d spin=%d",
              p, RH->hold_expected_pos[p], RH->hold_expected_rot[p], s->pos[p], s->rot[p]);
    }
}

/* -- Text helpers ------------------------------------------------------------ */

/* "45s", "11m08s", "1h02m03s". */
static const char *fmt_dur(char *b, size_t n, double sec) {
    const long t = (long)(sec + 0.5);
    if (t < 60)        snprintf(b, n, "%lds", t);
    else if (t < 3600) snprintf(b, n, "%ldm%02lds", t / 60, t % 60);
    else               snprintf(b, n, "%ldh%02ldm%02lds", t / 3600, (t / 60) % 60, t % 60);
    return b;
}

/* "12345", "1.2M", "3.4G". */
static const char *fmt_cnt(char *b, size_t n, uint64_t v) {
    if (v < 1000000ULL)         snprintf(b, n, "%" PRIu64, v);
    else if (v < 1000000000ULL) snprintf(b, n, "%.1fM", (double)v / 1e6);
    else if (v < 1000000000000ULL) snprintf(b, n, "%.2fG", (double)v / 1e9);
    else                        snprintf(b, n, "%.2fT", (double)v / 1e12);
    return b;
}

static void print_time_stamp(const char *what, double wall) {
    char buf[64];
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S UTC", &tmv);
    printf("[time] run %s %s", what, buf);
    if (wall >= 0.0) {
        const long w = (long)(wall + 0.5);
        printf(" (wall %ld:%02ld:%02ld)", w / 3600, (w / 60) % 60, w % 60);
    }
    printf("\n");
}

/* "CCW:BOTTOM>RIGHT>TOP" (compact) or "CCW BOTTOM > RIGHT > TOP". */
static void spiral_text(bool rev, int rotate, int rounds, bool compact, char *out, size_t n) {
    size_t at = (size_t)snprintf(out, n, "%s%s", rev ? "CW" : "CCW", compact ? ":" : " ");
    for (int r = 1; r <= rounds && at < n; r++)
        at += (size_t)snprintf(out + at, n - at, "%s%s", r == 1 ? "" : compact ? ">" : " > ",
                               side_text(rev, rotate, r));
}

/* The rotation that makes `rounds` rounds in direction rev end on side F. */
static int rotate_for(bool rev, int rounds, int F) {
    for (int R = 0; R < 4; R++) if (side_index(rev, R, rounds) == F) return R;
    return 0;
}

/* --trim without --rotate: the side of the board with the most empty cells in
   its strip (the default final side among equals). */
static int emptiest_side(const int pos[NUM_PIECES], int W) {
    bool has[PUZZLE_SIDE][PUZZLE_SIDE] = {{ false }};
    for (int p = 0; p < NUM_PIECES; p++) if (pos[p] != 999) has[pos[p] / PUZZLE_SIDE][pos[p] % PUZZLE_SIDE] = true;
    const int F0 = side_index(o_reverse, o_rotate, o_rounds);
    int best = F0, most = -1;
    for (int k = 0; k < 4; k++) {
        const int F = (F0 + k) & 3;
        int n = 0;
        for (int i = 0; i < W; i++)
            for (int j = 0; j < PUZZLE_SIDE; j++) {
                const int e = PUZZLE_SIDE - 1 - i;      /* RIGHT, TOP, LEFT, BOTTOM */
                n += !(F == 0 ? has[j][e] : F == 1 ? has[e][j] : F == 2 ? has[j][i] : has[i][j]);
            }
        if (n > most) { most = n; best = F; }
    }
    return best;
}

static bool run_stopped(void) {
    if (g_stop) return true;
    if (g_max_wall_sec > 0.0 && omp_get_wtime() - g_t_start >= g_max_wall_sec) return true;
    if (g_max_boards > 0) {
        uint64_t e;
        #pragma omp atomic read
        e = g_emitted;
        if (e >= g_max_boards) return true;
    }
    return false;
}

static void progress_tick(void) {
    #pragma omp critical(progress)
    {
        double now = omp_get_wtime();
        if (now >= g_next_progress) {
            g_next_progress = now + 60.0;
            uint64_t n;
            #pragma omp atomic read
            n = g_nodes_all;
            uint32_t done;
            #pragma omp atomic read
            done = g_boards_done;
            char b1[32], b2[32];
            double el = now - g_t_start;
            printf("[progress] %s pass %d: %u/%u searches finished; best gain over a pass start %s%d; "
                   "nodes %s (%.0f M/s)\n",
                   fmt_dur(b1, sizeof b1, el), g_pass, done, g_boards_total,
                   g_best_gain == INT_MIN ? "n/a " : g_best_gain >= 0 ? "+" : "",
                   g_best_gain == INT_MIN ? 0 : g_best_gain,
                   fmt_cnt(b2, sizeof b2, n), el > 0 ? (double)n / el / 1e6 : 0.0);
            fflush(stdout);
        }
    }
}

/* -- Jobs and passes ---------------------------------------------------------- */

enum { ST_DONE, ST_BUDGET, ST_STOPPED, ST_SKIP, ST_DUP };
static const char *k_status[] = { "DONE", "BUDGET", "STOPPED", "SKIP", "DUP" };
static const char *k_db_how[4] = { "reused", "built", "filtered", "family-built+filtered" };

/* An input board. */
typedef struct {
    uint32_t line;
    char     id[96];
    char     bad[160];                  /* set when the row is not a board */
    UBoard   input;
    int      best;                      /* deepest board written, -1 = none */
    int      reach;                     /* deepest board reached, -1 = none */
    uint32_t written, searches;
    bool     searched;                  /* pass 1 searched it (not SKIP or DUP) */
    int      best_score;                /* best score of its search results, -1 = none */
    uint32_t dup_of;                    /* pass 1 DUP: the line searched instead */
} Line;

/* One search: an input board in pass 1, and in each later pass one tie of a
   search of the pass before. path names the tie it starts from ("3-1": tie 1
   of the pass-2 search from pass-1 tie 3); a written tie appends its index. */
#define PATH_LEN 96
typedef struct {
    uint32_t li;                        /* index into g_lines */
    int      pass;
    char     path[PATH_LEN];
    UBoard   cur;                       /* the start board */
    UBoard  *ties; uint32_t n_ties;     /* result: its ties, or the start board */
    bool     ties_are_cur;              /* the result is the start board itself */
    int      no_gain;                   /* passes in a row without a gain */
    bool     ran, leaf, written;
    uint32_t fam;                       /* the search it comes from, UINT32_MAX in pass 1 */
    uint64_t common[4];                 /* pieces placed alike in all of that search's results */
} Job;

static Line    *g_lines = NULL;
static uint32_t g_nlines = 0;
static Job     *g_jobs = NULL;
static uint32_t g_njobs = 0, g_jobs_cap = 0;

/* Ties found per search, for the summary. */
static uint64_t *g_found = NULL; static uint32_t *g_apart = NULL;
static uint32_t g_nfound = 0, g_found_cap = 0, g_apart_over = 0;

static Job *job_new(void) {
    if (g_njobs == g_jobs_cap) {
        g_jobs_cap = g_jobs_cap ? g_jobs_cap * 2 : 256;
        g_jobs = xrealloc(g_jobs, (size_t)g_jobs_cap * sizeof(Job));
    }
    Job *j = &g_jobs[g_njobs++];
    memset(j, 0, sizeof *j);
    return j;
}

/* The path of result k of a job: the job's own when the result is its start. */
static void tie_path(const Job *j, uint32_t k, char out[PATH_LEN]) {
    int n;
    if (j->ties_are_cur) n = snprintf(out, PATH_LEN, "%s", j->path);
    else if (j->path[0]) n = snprintf(out, PATH_LEN, "%s-%u", j->path, k + 1);
    else n = snprintf(out, PATH_LEN, "%u", k + 1);
    if (n < 0 || n >= PATH_LEN) fatal("board path too long (lower --passes or --ties)");
}

/* Boards written so far, as hashes of their placements: a board is written
   once, whichever search or line reaches it again. */
static uint64_t *g_seen = NULL; static size_t g_seen_sz = 0, g_seen_n = 0;
static bool seen_insert(uint64_t key) {
    if (!key) key = 1;
    if (2 * (g_seen_n + 1) > g_seen_sz) {
        size_t nsz = g_seen_sz ? g_seen_sz * 2 : 4096;
        uint64_t *t = calloc(nsz, sizeof *t);
        if (!t) fatal("out of memory");
        for (size_t i = 0; i < g_seen_sz; i++) {
            if (!g_seen[i]) continue;
            size_t h = (size_t)(g_seen[i] & (nsz - 1));
            while (t[h]) h = (h + 1) & (nsz - 1);
            t[h] = g_seen[i];
        }
        free(g_seen); g_seen = t; g_seen_sz = nsz;
    }
    size_t h = (size_t)(key & (g_seen_sz - 1));
    while (g_seen[h]) { if (g_seen[h] == key) return false; h = (h + 1) & (g_seen_sz - 1); }
    g_seen[h] = key; g_seen_n++;
    return true;
}

/* A line for the user when a new board is a special one: each kind once per run. */
static void congratulate(const UBoard *in, const UBoard *u, const char *id) {
    static bool said[4];
    if (!memcmp(in->pos, u->pos, sizeof u->pos) && !memcmp(in->rot, u->rot, sizeof u->rot)) return;
    const int empty = NUM_PIECES - u->placed;
    if (u->inner == 364 && !said[0]) {
        said[0] = true;
        printf("*** Congratulations! Full inner board: all 196 inner pieces placed (%s) ***\n", id);
    }
    if (u->score >= 466 && !said[1]) {
        said[1] = true;
        printf("*** Congratulations! High score: %d of 480 (%s) ***\n", u->score, id);
    }
    if (empty <= 5 && !u->breaks && !said[2]) {
        said[2] = true;
        printf("*** Congratulations! Nearly full board: %d empty and no breaks (%s) ***\n", empty, id);
    }
    if (u->score == 480 && !said[3]) {
        said[3] = true;
        printf("*** Congratulations! Full solution: 256 pieces, score 480 (%s) ***\n", id);
    }
}

static void write_row(Line *L, const char *path, const UBoard *u) {
    if (u->tag != 'i' && u->tag != 'f' && u->score > L->best_score) L->best_score = u->score;
    uint64_t key = 14695981039346656037ULL;
    for (int i = 0; i < NUM_PIECES; i++) key = mix64(key, (uint64_t)(uint16_t)u->pos[i] << 2 | u->rot[i]);
    if (!o_columns && !seen_insert(key)) { g_stats.emit_twin++; return; }   /* --columns: one row per input */
    char id[256];
    if (o_passes > 1) snprintf(id, sizeof id, "%s_%up%u%c%s", L->id, L->line, u->pass, u->tag, path);
    else              snprintf(id, sizeof id, "%s_%u%c%s", L->id, L->line, u->tag, path);
    fprintf(g_out_fp, "%s, %d", id, u->score);
    for (int i = 0; i < NUM_PIECES; i++) fprintf(g_out_fp, ", %d", u->pos[i]);
    for (int i = 0; i < NUM_PIECES; i++) fprintf(g_out_fp, ", %d", u->rot[i]);
    fputc('\n', g_out_fp);
    congratulate(&L->input, u, id);
    #pragma omp atomic
    g_emitted++;
    L->written++;
    if (u->placed > L->best) L->best = u->placed;
    switch (u->tag) {
        case 's': g_stats.emit_solved++; break;
        case 'j': g_stats.emit_joined++; break;
        case 'f': g_stats.emit_filled++; break;
        case 'i': g_stats.emit_input++; break;
        case 'r': g_stats.emit_reflow++; break;
        default:  g_stats.emit_deepest++; break;
    }
    if (u->placed > g_stats.best_placed ||
        (u->placed == g_stats.best_placed && u->score > g_stats.best_score)) {
        g_stats.best_placed = u->placed; g_stats.best_score = u->score;
        g_stats.best_line = L->line;
        snprintf(g_stats.best_id, sizeof g_stats.best_id, "%s", id);
    }
}

/* A job's result is final: write it, plus a greedy fill of its first board
   when --breaks asks. The fill runs on the calling thread's context, which
   still holds this job's pass. */
static void write_job(Job *j, bool can_fill) {
    if (j->written || !j->n_ties) { j->written = true; return; }
    j->written = true;
    Line *L = &g_lines[j->li];
    UBoard fill; bool have_fill = false; int fill_spent = -1;
    if (g_max_breaks > 0 && can_fill) {
        int pos[NUM_PIECES], rot[NUM_PIECES];
        ub_arrays(&j->ties[0], pos, rot);
        if (g_reverse) mirror_line(pos, rot);
        Snap s; memset(&s, 0, sizeof s);
        for (int p = 0; p < NUM_PIECES; p++) { s.pos[p] = pos[p]; s.rot[p] = rot[p]; if (pos[p] != 999) s.placed++; }
        RH->clue_orient = g_clue_mask ? rh_clue_orient_of(pos, rot) : -1;
        restore_snap(&s);
        fill_spent = greedy_fill();
        if (fill_spent <= g_max_breaks) {
            Snap f; snapshot(&f);
            snap_to_user(&f, &fill);
            fill.tag = 'f'; fill.pass = (uint8_t)j->pass;
            have_fill = true;
        }
    }
    #pragma omp critical(report)
    {
        char path[PATH_LEN];
        for (uint32_t k = 0; k < j->n_ties; k++) {
            if (g_max_boards > 0 && g_emitted >= g_max_boards) break;
            if (!o_emit_any && j->ties[k].score < L->input.score) { g_stats.emit_below++; continue; }
            tie_path(j, k, path);
            write_row(L, path, &j->ties[k]);
        }
        if (have_fill && (!g_max_boards || g_emitted < g_max_boards)) {
            tie_path(j, 0, path);
            write_row(L, path, &fill);
        }
        fflush(g_out_fp);
        if (g_max_breaks > 0 && can_fill) {
            printf("[fill] line=%u id=%s%s%s breaks=%d %s\n", L->line, L->id,
                   j->path[0] ? " branch=" : "", j->path, fill_spent,
                   have_fill ? "written" : "over --breaks, not written");
        }
    }
    free(j->ties); j->ties = NULL;
}

static int skip_class(const char *why) {
    if (strstr(why, "is empty")) return 0;
    if (strstr(why, "break in kept")) return 1;
    if (strstr(why, "does not fit")) return 2;
    return 3;
}

/* The result of a later pass that found nothing better is its start board. */
static void result_is_cur(Job *j) {
    if (j->pass == 1) return;
    j->ties = xmalloc(sizeof(UBoard));
    j->ties[0] = j->cur; j->n_ties = 1; j->ties_are_cur = true;
}

/* --rounds 4: per level, room for one database cell's records. */
static void ord_reserve(Rh *rh) {
    if (rh->rounds != 4) return;
    const size_t per = (size_t)rh->db->max_cell_n + 1, need = (size_t)NLV * per;
    if (rh->ord_cap < need) {
        free(rh->ord); free(rh->ord_reach);
        rh->ord = xmalloc(need * sizeof(uint32_t));
        rh->ord_reach = xmalloc(need);
        rh->ord_cap = need;
    }
    rh->ord_per = per;
}

/* One search, on the calling thread's context. */
static void run_job_pass(Job *j) {
    Rh *rh = RH;
    Line *L = &g_lines[j->li];
    const int pass = j->pass;
    char passtxt[PATH_LEN + 32] = "";
    if (o_passes > 1)
        snprintf(passtxt, sizeof passtxt, " pass=%d%s%s", pass, j->path[0] ? " branch=" : "", j->path);
    j->ran = true;

    if (L->bad[0]) {
        #pragma omp critical(report)
        {
            printf("[board] line=%u id=%s%s status=SKIP reason=\"%s\"\n", L->line, L->id, passtxt, L->bad);
            g_stats.skip++; g_stats.skip_why[3]++;
            g_boards_done++;
        }
        j->leaf = true;
        return;
    }

    /* Configuration: pass 1 as asked; later passes reverse the spiral, keep the
       final side and hold its far half. */
    int pos[NUM_PIECES], rot[NUM_PIECES];
    ub_arrays(&j->cur, pos, rot);
    const int F = o_trim && !o_rotate_set ? emptiest_side(pos, o_W ? o_W : 4) :
                  side_index(o_reverse, o_rotate, o_rounds);
    rh->rounds = o_rounds;
    if (o_trim) { rh->rotate = rotate_for(g_reverse, o_rounds, F); rh->hold_band = false; }
    else if (pass == 1) { rh->rotate = o_rotate; rh->hold_band = o_hold_band; }
    else           { rh->rotate = rotate_for(g_reverse, o_rounds, F); rh->hold_band = true; }
    bool ok = load_and_cut(L->line, L->id, pos, rot, o_W);
    if (!ok) {
        #pragma omp critical(report)
        {
            printf("[board] line=%u id=%s%s status=SKIP reason=\"%s\"\n",
                   L->line, L->id, passtxt, rh->board_reason);
            if (pass == 1) { g_stats.skip++; g_stats.skip_why[skip_class(rh->board_reason)]++; }
            else g_stats.later_skip++;
            g_boards_done++;
        }
        result_is_cur(j);
        j->leaf = true;
        write_job(j, false);
        return;
    }

    /* The same kept region (and pass) as a search already made: same result. */
    uint64_t key = mix64(mix64(core_hash(), (uint64_t)pass), (uint64_t)(rh->rounds * 8 + rh->rotate));
    uint32_t prev;
    #pragma omp critical(dedup)
    prev = dup_insert(key, (uint32_t)(j - g_jobs));
    if (prev != UINT32_MAX) {
        const Job *pj = &g_jobs[prev];
        #pragma omp critical(report)
        {
            printf("[board] line=%u id=%s%s status=DUP reason=\"same kept region as line %u%s%s, "
                   "which is searched instead\"\n", L->line, L->id, passtxt, g_lines[pj->li].line,
                   pj->path[0] ? " branch " : "", pj->path);
            if (pass == 1) { g_stats.dup++; L->dup_of = pj->li; } else g_stats.later_dup++;
            if (pass > 1 && j->cur.placed > L->reach) L->reach = j->cur.placed;
            g_boards_done++;
        }
        j->leaf = true;
        return;
    }
    if (pass == 1) {
        L->searched = true;
        #pragma omp atomic
        g_stats.searched++;
    } else {
        #pragma omp atomic
        g_stats.hold_passes++;
    }

    /* The database: every piece but the kept ones, reused while that set holds. */
    uint64_t ex[4];
    memcpy(ex, rh->base_used, sizeof ex);
    /* A later pass's searches from one search's results (a family) keep nearly
       the same pieces: one database excluding the pieces they all keep is
       built per family and thread, and each search filters it. */
    RhDb *d = rh->db = g_all.ready && g_all.W == rh->W ? &g_all : rh->own_db;
    double t0 = omp_get_wtime();
    int how = 0;                        /* 0 reused, 1 built, 2 filtered, 3 family built + filtered */
    if (d != &g_all && !(d->ready && d->W == rh->W && !memcmp(d->exclude, ex, sizeof ex))) {
        if (j->fam == UINT32_MAX) {
            build_chain_db(d, rh->W, ex); how = 1;
        } else {
            RhDb *b = rh->base;
            bool ok = b->ready && b->W == rh->W && rh->base_fam == j->fam;
            for (int k = 0; k < 4 && ok; k++) ok = (b->exclude[k] & ~ex[k]) == 0;
            how = 2;
            if (!ok) {
                uint64_t be[4];
                for (int k = 0; k < 4; k++) be[k] = ex[k] & j->common[k];
                build_chain_db(b, rh->W, be); rh->base_fam = j->fam; how = 3;
            }
            derive_chain_db(d, b, ex);
        }
    }
    double db_sec = omp_get_wtime() - t0;
    #pragma omp atomic
    g_stats.db_how[how]++;
    if (g_verbose)
        printf("[db] line=%u W=%d %s records=%" PRIu64 " cells=%" PRIu64 " bytes=%.2fGB sec=%.3f\n",
               L->line, rh->W, k_db_how[how], d->records, d->used_cells,
               (double)(d->bytes + d->succ_bytes + d->pids_bytes) / 1e9, db_sec);
    if (g_verbose && rh->hold_band && !rh->hold_active && rh->hold_reason[0] && pass > 1)
        printf("[hold] line=%u note=\"%s\"\n", L->line, rh->hold_reason);

    /* The search. */
    RhShared *sh = rh->sh;
    sh_reset(sh, mix64(mix64(key, L->line), 0x5eed));
    memset(&rh->ct, 0, sizeof rh->ct);
    rh->nodes = rh->nodes_flushed = 0; rh->tick = 0; rh->stop_now = false;
    memset(rh->verbose_seen, 0, sizeof rh->verbose_seen);
    uint64_t evals0 = 0;
    for (int r = 1; r <= MAX_ROUNDS; r++) evals0 += rh->rd[r].oc.evals;
    const int start_placed = j->cur.placed;
    if (rh->rounds == 4) { tails_prepare(); ord_reserve(rh); }
    sh->t_config = omp_get_wtime();
    if (!run_stopped()) { if (o_trim && rh->rounds == 4) trim_run(); else run_round(1); }
    else { sh->truncated = true; }
    double sec = omp_get_wtime() - sh->t_config;
    {
        uint64_t dn = rh->nodes - rh->nodes_flushed;
        rh->nodes_flushed = rh->nodes;
        #pragma omp atomic
        g_nodes_all += dn;
    }
    int status = !sh->truncated ? ST_DONE : run_stopped() ? ST_STOPPED : ST_BUDGET;

    /* Results: the most diverse ties at the deepest reach, past the kept region. */
    int got = sh->best_depth;
    uint32_t pool_n = got > rh->base_kept ? sh->best_n : 0;
    uint64_t found = pool_n ? sh->found : 0;
    uint32_t *picks = xmalloc((g_ties ? g_ties : 1) * sizeof *picks);
    uint32_t apart = select_ties(sh->best, pool_n, g_ties, picks);
    uint32_t nc = apart < g_ties ? apart : g_ties;
    if (nc && (got >= start_placed || o_emit_any)) {
        j->ties = xmalloc(nc * sizeof(UBoard)); j->n_ties = nc;
        for (uint32_t k = 0; k < nc; k++) {
            const Snap *s = &sh->best[picks[k]];
            verify_hold(s);
            UBoard *u = &j->ties[k];
            snap_to_user(s, u);
            u->pass = (uint8_t)pass;
            u->tag = u->placed == (o_no_edge ? g_num_inner : NUM_PIECES) ? 's' : (u->breaks > 0 && rh->hold_active) ? 'j' : 'd';
        }
    } else {
        result_is_cur(j);
    }
    free(picks);
    bool gained = nc && got > start_placed;
    j->no_gain = gained ? 0 : j->no_gain + 1;

    /* Why a pass fell short of its start: the first round that never completed. */
    char why[200] = "";
    int stuck = 0;
    if (got < start_placed || !nc) {
        for (int r = 1; r <= rh->rounds && !stuck; r++) if (!rh->ct.done[r]) stuck = r;
        if (stuck && stuck < rh->rounds) {
            int n = snprintf(why, sizeof why, "no %s strip completes (round %d of %d)",
                             side_text(g_reverse, rh->rotate, stuck), stuck, rh->rounds);
            if (rh->ct.refuted_what && rh->ct.refuted_round == stuck && n > 0 && (size_t)n < sizeof why)
                snprintf(why + n, sizeof why - (size_t)n, "; first refuted by %s at level %d",
                         rh->ct.refuted_what, rh->ct.refuted_level);
        } else if (status != ST_DONE) {
            snprintf(why, sizeof why, "the time ran out before the start board was matched");
        } else if (!nc) {
            snprintf(why, sizeof why, "nothing placed beyond the kept region");
        }
    }

    j->leaf = pass >= o_passes || j->no_gain >= 2 || status == ST_STOPPED || !j->n_ties;
    char sp[64]; spiral_text(g_reverse, rh->rotate, rh->rounds, true, sp, sizeof sp);
    char hold[96] = "";
    if (o_keep_base) snprintf(hold, sizeof hold, " base=%s", rh->base_ok ? "kept" : "free");
    if (o_trim) {
        const size_t n = strlen(hold);
        if (o_trim == TRIM_AUTO)
            snprintf(hold + n, sizeof hold - n, " beams=%u best_beam=%u completions=%" PRIu64,
                     rh->trim_beams, rh->trim_best, rh->trim_sides);
        else snprintf(hold + n, sizeof hold - n, " completions=%" PRIu64, rh->trim_sides);
    }
    if (rh->hold_band)
        snprintf(hold, sizeof hold, " hold=%s", rh->hold_report == HOLD_REPORT_ACTIVE ? "" :
                 rh->hold_report == HOLD_REPORT_FALLBACK ? "fallback" : "empty");
    if (rh->hold_band && rh->hold_report == HOLD_REPORT_ACTIVE)
        snprintf(hold, sizeof hold, " hold=%d", rh->hold_kept);
    double osec = rh->ct.oracle_sec;
    #pragma omp critical(report)
    {
        printf("[board] line=%u id=%s%s status=%s pieces=%d->%d (%+d) ties=%u apart=%u%s found=%" PRIu64
               " spiral=%s W=%d%s sec=%.1f",
               L->line, L->id, passtxt, k_status[status], start_placed, got, got - start_placed,
               nc, apart, found > pool_n ? "+" : "", found, sp, rh->W, hold, sec);
        if (why[0]) printf(" why=\"%s\"", why);
        printf("\n");
        if (g_verbose) {
            uint64_t evals = 0;
            for (int r = 1; r <= MAX_ROUNDS; r++) evals += rh->rd[r].oc.evals;
            char b1[32], b2[32];
            printf("[result] line=%u%s kept=%d nodes=%s db=%.2fs oracle_states=%s far_end=%d "
                   "strips(entered/completed)=", L->line, passtxt, rh->base_kept,
                   fmt_cnt(b1, sizeof b1, rh->nodes), db_sec, fmt_cnt(b2, sizeof b2, evals - evals0),
                   got > rh->base_kept ? sh->best_back : 0);
            for (int r = 1; r <= rh->rounds; r++)
                printf("%s%u/%u", r == 1 ? "" : ",", rh->ct.strips[r], rh->ct.done[r]);
            printf("\n");
        }
        fflush(stdout);
        if (found) {
            if (g_nfound == g_found_cap) {
                g_found_cap = g_found_cap ? g_found_cap * 2 : 1024;
                g_found = xrealloc(g_found, g_found_cap * sizeof *g_found);
                g_apart = xrealloc(g_apart, g_found_cap * sizeof *g_apart);
            }
            g_found[g_nfound] = found; g_apart[g_nfound++] = apart;
            if (apart > g_ties) g_apart_over++;
        }
        L->searches++;
        if (j->n_ties && j->ties[0].placed > L->reach) L->reach = j->ties[0].placed;
        g_stats.nodes += rh->nodes;
        g_stats.db_sec += db_sec; g_stats.oracle_sec += osec; g_stats.search_sec += sec;
        if (status == ST_DONE) g_stats.done++;
        else if (status == ST_BUDGET) g_stats.budget++;
        else g_stats.stopped++;
        if (stuck) g_stats.stuck_round[stuck]++;
        if (o_trim == TRIM_AUTO && rh->trim_stop >= 0) {
            g_stats.trim_stop[rh->trim_stop]++;
            g_stats.trim_beams += rh->trim_beams; g_stats.trim_sides += rh->trim_sides;
            if (rh->trim_best) g_stats.trim_from[rh->trim_best > 1]++;
        }
        g_boards_done++;
    }
    if (j->leaf) write_job(j, true);
}

/* Seed space of a pass: --cw works on the mirrored seed. Everything derived from
   the seed is rebuilt, and every database is dropped. */
static bool g_dir_ready = false;
static void set_direction(bool rev) {
    if (g_dir_ready && rev == g_reverse) return;
    if (rev != g_reverse) { mirror_seed(); g_reverse = rev; }
    build_catalog_indices();
    memset(g_db_exclude, 0, sizeof g_db_exclude);
    build_edge_terminal_pool();
    init_clue_table();
    bc_tables();
    for (int t = 0; t < g_nthreads; t++) { db_free(&g_dbs[t]); db_free(&g_bases[t]); }
    g_dir_ready = true;
}

/* --trim at W = 5: one database with every piece, for all threads and boards.
   It costs the search nothing (a clash with a kept piece is one test) and
   saves a build of most of a minute and 1.6 GB per thread. */
static void shared_db_build(void) {
    static const uint64_t none[4] = { 0, 0, 0, 0 };
    const double t0 = omp_get_wtime();
    build_chain_db(&g_all, o_W, none);
    rv_ensure(&g_all);
    g_stats.db_how[1]++;
    g_stats.db_sec += omp_get_wtime() - t0;
    if (g_verbose)
        printf("[db] W=%d shared by all boards: records=%" PRIu64 " bytes=%.2fGB sec=%.1f\n", o_W, g_all.records,
               (double)(g_all.bytes + g_all.succ_bytes + g_all.pids_bytes + g_all.rv_off_bytes +
                        g_all.rv_rec_bytes) / 1e9, omp_get_wtime() - t0);
}

/* Each result board of an unfinished search of the pass before starts a search
   of this pass. */
static void spawn_children(int pass) {
    uint32_t n = g_njobs;
    for (uint32_t i = 0; i < n; i++) {
        if (g_jobs[i].pass != pass - 1 || !g_jobs[i].ran || g_jobs[i].leaf) continue;
        uint64_t common[4] = { 0, 0, 0, 0 };
        {
            const Job *p = &g_jobs[i];
            for (int q = 0; q < NUM_PIECES; q++) {
                bool same = p->ties[0].pos[q] != 999;
                for (uint32_t k = 1; k < p->n_ties && same; k++)
                    same = p->ties[k].pos[q] == p->ties[0].pos[q] && p->ties[k].rot[q] == p->ties[0].rot[q];
                if (same) used_set(common, (uint16_t)q);
            }
        }
        for (uint32_t k = 0; k < g_jobs[i].n_ties; k++) {
            Job *c = job_new();                 /* may move g_jobs */
            const Job *p = &g_jobs[i];
            c->li = p->li; c->pass = pass; c->no_gain = p->no_gain;
            c->cur = p->ties[k];
            c->fam = i;
            memcpy(c->common, common, sizeof common);
            tie_path(p, k, c->path);
        }
        free(g_jobs[i].ties); g_jobs[i].ties = NULL; g_jobs[i].n_ties = 0;
        g_jobs[i].written = true;           /* handed on to its children */
    }
}

static void run_pass(int pass) {
    if (run_stopped()) return;
    if (pass > 1) spawn_children(pass);
    uint32_t *act = xmalloc((g_njobs ? g_njobs : 1) * sizeof *act), n = 0;
    for (uint32_t i = 0; i < g_njobs; i++) if (g_jobs[i].pass == pass && !g_jobs[i].ran) act[n++] = i;
    if (!n) { free(act); return; }
    g_pass = pass; g_boards_done = 0; g_boards_total = n;
    set_direction(o_reverse ^ ((pass - 1) & 1));
    if (o_trim && o_W == MAX_W) shared_db_build();
    /* one side takes well under a second: never worth splitting */
    bool parallel = g_nthreads > 1 && (n >= (uint32_t)g_nthreads || o_rounds == 1);
    g_split = !parallel;
    if (o_passes > 1) {
        char b[32];
        printf("\n[pass] %d of %d: %s, %u search(es), %s (elapsed %s)\n", pass, o_passes,
               g_reverse ? "CW" : "CCW", n,
               parallel ? "one search per thread" : "searches one at a time, split over the threads",
               fmt_dur(b, sizeof b, omp_get_wtime() - g_t_start));
        fflush(stdout);
    }
    /* A family (the searches from one search's results, contiguous in act[])
       runs on one thread, so its shared database is built once. */
    uint32_t *fam = xmalloc((n + 1) * sizeof *fam), nf = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!i || g_jobs[act[i]].fam == UINT32_MAX || g_jobs[act[i]].fam != g_jobs[act[i-1]].fam) fam[nf++] = i;
    fam[nf] = n;
    if (parallel && nf >= (uint32_t)g_nthreads) {
        #pragma omp parallel num_threads(g_nthreads)
        {
            RH = g_ctx[omp_get_thread_num()];
            #pragma omp for schedule(dynamic, 1)
            for (uint32_t f = 0; f < nf; f++)
                for (uint32_t i = fam[f]; i < fam[f+1]; i++) {
                    if (run_stopped()) break;
                    run_job_pass(&g_jobs[act[i]]);
                }
            RH = NULL;
        }
    } else if (parallel) {
        #pragma omp parallel num_threads(g_nthreads)
        {
            RH = g_ctx[omp_get_thread_num()];
            #pragma omp for schedule(dynamic, 1)
            for (uint32_t i = 0; i < n; i++) {
                if (run_stopped()) continue;
                run_job_pass(&g_jobs[act[i]]);
            }
            RH = NULL;
        }
    } else {
        RH = g_ctx[0];
        for (uint32_t i = 0; i < n && !run_stopped(); i++) run_job_pass(&g_jobs[act[i]]);
        RH = NULL;
    }
    free(fam); free(act);
}

/* After the last pass (or a stop): every result not yet written is, and each
   board's line says how far it got. */
static void finish_run(void) {
    RH = g_ctx[0];
    for (uint32_t i = 0; i < g_njobs; i++) {
        Job *j = &g_jobs[i];
        if (j->written) continue;
        if (!j->ran) { if (j->pass > 1) result_is_cur(j); else continue; }
        write_job(j, false);
    }
    RH = NULL;
    /* A searched board (or one whose search another board made) whose results
       all score below it is written as it came, unless --emit_any. */
    for (uint32_t i = 0; i < g_nlines && !o_emit_any; i++) {
        Line *L = &g_lines[i];
        if (!L->searched && L->dup_of == UINT32_MAX) continue;
        int best = L->best_score;
        if (L->dup_of != UINT32_MAX && g_lines[L->dup_of].best_score > best)
            best = g_lines[L->dup_of].best_score;
        if (best >= L->input.score) continue;
        if (g_max_boards > 0 && g_emitted >= g_max_boards) break;
        UBoard u = L->input;
        u.tag = 'i'; u.pass = 1;
        write_row(L, "", &u);
    }
    fflush(g_out_fp);
    for (uint32_t i = 0; i < g_nlines; i++) {
        Line *L = &g_lines[i];
        if (!L->searched) continue;
        int fin = L->reach;
        if (fin < 0 || fin < L->input.placed) g_stats.gain_neg++;
        else if (fin == L->input.placed) g_stats.gain_zero++;
        else g_stats.gain_pos++;
        if (o_passes > 1)
            printf("[final] line=%u id=%s pieces=%d->%d (%+d) searches=%u written=%u%s\n",
                   L->line, L->id, L->input.placed, fin < 0 ? L->input.placed : fin,
                   fin < 0 ? 0 : fin - L->input.placed, L->searches, L->written,
                   L->written ? "" : " (its searches repeat other boards' searches, written there)");
    }
}

/* -- Input ------------------------------------------------------------------- */

/* Stream the next data row; blank/comment lines do not count. */
static bool read_next_board(FILE *f, char **line, size_t *cap, uint32_t *data_index,
                            char id_out[96], int pos[NUM_PIECES], int rot[NUM_PIECES]) {
    while (getline(line, cap, f) > 0) {
        char *q = *line;
        while (*q == ' ' || *q == '\t') q++;
        if (*q=='\0'||*q=='\n'||*q=='\r'||*q=='#'||*q=='%') continue;
        uint32_t idx = (*data_index)++;
        if (!parse_fields(q, id_out, pos, rot))
            fatal("boards CSV data row %u has an invalid numeric tail (needs at "
                  "least %d fields including id)", idx, 1 + 2*NUM_PIECES);
        return true;
    }
    return false;
}

static uint32_t read_jobs(const char *path, uint32_t *data_rows) {
    FILE *f = fopen(path, "r");
    if (!f) fatal("cannot open boards CSV %s: %s", path, strerror(errno));
    char *line = NULL; size_t cap = 0;
    uint32_t idx = 0, lcap = 0;
    char id[96]; int pos[NUM_PIECES], rot[NUM_PIECES];
    while (read_next_board(f, &line, &cap, &idx, id, pos, rot)) {
        uint32_t li = idx - 1;
        if (li < o_line_first) continue;
        if (o_line_count && li >= o_line_first + o_line_count) continue;
        if (g_nlines == lcap) { lcap = lcap ? lcap * 2 : 256; g_lines = xrealloc(g_lines, lcap * sizeof(Line)); }
        Line *L = &g_lines[g_nlines++];
        memset(L, 0, sizeof *L);
        L->line = li; L->best = L->reach = L->best_score = -1; L->dup_of = UINT32_MAX;
        snprintf(L->id, sizeof L->id, "%s", id[0] ? id : "p");
        for (int p = 0; p < NUM_PIECES && !L->bad[0]; p++) {
            if (pos[p] == 999) continue;
            if (pos[p] < 0 || pos[p] >= NUM_PIECES || rot[p] < 0 || rot[p] > 3)
                snprintf(L->bad, sizeof L->bad, "not a board: piece %d has cell %d and spin %d",
                         p, pos[p], rot[p]);
        }
        for (int p = 0; p < NUM_PIECES; p++) {
            bool ok = !L->bad[0];
            L->input.pos[p] = (int16_t)(ok ? pos[p] : 999);
            L->input.rot[p] = (uint8_t)(ok ? rot[p] : 0);
        }
    }
    free(line); fclose(f);
    *data_rows = idx;
    return g_nlines;
}

/* -- --columns: a W-column window slid across the frame ------------------------
 * Window columns c0..c0+W-1 are freed from frame row 0 up and refilled by an
 * exhaustive DFS, row by row from the bottom, each column ending at its own
 * height. The pool is the freed pieces plus every piece off the board. A
 * column may not end below its start height (its filled cells contiguous from
 * row 0); the best refill -- most pieces, then the tallest columns from left
 * to right, the first found among equals -- replaces the window only when it
 * places more pieces than were freed. A piece above a gap, and a clue piece on
 * its cell under the clue flags, stays where it is; the refill must match it.
 * The bound is a relaxed per-column reach (cx_reach); a window that runs out
 * of --time_limit keeps the best refill found, and its freed cells try their
 * own pieces first, so that refill is at least the original plus growth. */

#define CX_MAX_W 8
#define CX_MAX_M 4                      /* break layers of the reach bound */
#define CX_ANY   NUM_COLORS_TOTAL       /* a side with no neighbour to match */

/* Candidates by frame class (bit 0 bottom row, 1 top row, 2 left column, 3
   right column), bottom colour and left colour (or CX_ANY). A class admits
   only pieces seated legally on it, so the frame never needs checking. */
static Oriented *g_cx_ent = NULL;
static uint32_t  g_cx_off[16][NUM_COLORS_TOTAL][NUM_COLORS_TOTAL + 1];
static uint16_t  g_cx_cnt[16][NUM_COLORS_TOTAL][NUM_COLORS_TOTAL + 1];

static inline int cx_class(int r, int c) {
    return (r == 0) | (r == PUZZLE_SIDE-1) << 1 | (c == 0) << 2 | (c == PUZZLE_SIDE-1) << 3;
}

static void cx_build_index(void) {
    memset(g_cx_cnt, 0, sizeof g_cx_cnt);
    uint32_t total = 0;
    for (int fill = 0; fill < 2; fill++) {
        if (fill) {
            uint32_t at = 0;
            for (int k = 0; k < 16; k++)
                for (int b = 0; b < NUM_COLORS_TOTAL; b++)
                    for (int l = 0; l <= NUM_COLORS_TOTAL; l++) {
                        g_cx_off[k][b][l] = at; at += g_cx_cnt[k][b][l]; g_cx_cnt[k][b][l] = 0;
                    }
            free(g_cx_ent);
            g_cx_ent = xmalloc((size_t)(total ? total : 1) * sizeof(Oriented));
        }
        for (int k = 0; k < 16; k++) {
            bool fb = k & 1, ft = k & 2, fl = k & 4, fr = k & 8;
            if ((fb && ft) || (fl && fr)) continue;
            for (int pid = 0; pid < NUM_PIECES; pid++) {
                if (rh_zero_count(pid) != fb + ft + fl + fr) continue;
                for (uint8_t spin = 0; spin < 4; spin++) {
                    Oriented o = rh_oriented((uint16_t)pid, spin);
                    if ((fb && o.bottom) || (ft && o.top) || (fl && o.left) || (fr && o.right)) continue;
                    const int ls[2] = { o.left, CX_ANY };
                    for (int x = 0; x < 2; x++) {
                        uint16_t *n = &g_cx_cnt[k][o.bottom][ls[x]];
                        if (fill) g_cx_ent[g_cx_off[k][o.bottom][ls[x]] + *n] = o;
                        else total++;
                        (*n)++;
                    }
                }
            }
        }
    }
}

typedef struct {
    int      W, ncell, n_freed, n_cells;  /* n_cells: unfixed cells */
    Oriented g[PUZZLE_SIDE][CX_MAX_W];
    bool     has[PUZZLE_SIDE][CX_MAX_W], fixed[PUZZLE_SIDE][CX_MAX_W];
    int16_t  clue_pid[PUZZLE_SIDE][CX_MAX_W];   /* -1: no clue owed here */
    uint8_t  clue_spin[PUZZLE_SIDE][CX_MAX_W];
    uint8_t  cls[PUZZLE_SIDE][CX_MAX_W];
    uint8_t  free_above[PUZZLE_SIDE + 1][CX_MAX_W];  /* unfixed cells in rows >= r */
    int      wall_l[PUZZLE_SIDE], wall_r[PUZZLE_SIDE];
    int      h0[CX_MAX_W];
    int      hgt[CX_MAX_W];             /* PUZZLE_SIDE while open, else where it ended */
    uint8_t  reach[CX_MAX_W][PUZZLE_SIDE + 1][NUM_COLORS_TOTAL];
    /* --breaks: reachb[..][m-1] is the reach with m mismatches to spend */
    uint8_t  reachb[CX_MAX_W][PUZZLE_SIDE + 1][NUM_COLORS_TOTAL][CX_MAX_M];
    int      M;                         /* layers of reachb filled */
    /* Breaks owned per column: index j < W the window's columns, W the
       column right of it (its pieces' left sides face the window). base:
       on joints the window does not touch; nb: placed by the search; cap:
       the most the column may end with. */
    int      base[CX_MAX_W + 1], nb[CX_MAX_W + 1], cap[CX_MAX_W + 1];
    int      breaks;                    /* sum of nb */
    bool     allow, has_out;            /* allow: phase B, breaks may be placed */
    Oriented orig[PUZZLE_SIDE][CX_MAX_W];   /* the freed pieces, tried first */
    uint64_t used[4];                   /* pieces on the board outside the free cells */
    const uint64_t *clue_bar;           /* clue pieces: only on their own cell */
    int      placed;
    int      best[2 + CX_MAX_W];        /* (pieces, -breaks, heights left to right) */
    Oriented bg[PUZZLE_SIDE][CX_MAX_W];
    bool     bhas[PUZZLE_SIDE][CX_MAX_W];
    bool     found, stop, budget, halted;
    uint64_t nodes;
    double   t0;
} CxWin;

static int cx_cmp(const int *a, const int *b, int n) {
    for (int i = 0; i < n; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

static void cx_clock(CxWin *w) {
    double now = omp_get_wtime();
    if (g_stop || (g_max_wall_sec > 0.0 && now - g_t_start >= g_max_wall_sec)) {
        w->stop = true; w->halted = true;
    } else if (g_config_time_sec > 0.0 && now - w->t0 >= g_config_time_sec) {
        w->stop = true; w->budget = true;
    }
}

/* Height reachable by column k from height r with colour b on top, spending
   at most m mismatches (beyond CX_MAX_M: no bound). */
static inline int cx_H(const CxWin *w, int k, int r, int b, int m) {
    if (r == PUZZLE_SIDE) return PUZZLE_SIDE;
    if (m <= 0) return w->reach[k][r][b];
    if (m > w->M) return PUZZLE_SIDE;
    return w->reachb[k][r][b][m - 1];
}

/* Breaks the window's column j may still place; its right side is owned by
   column j+1, or by the column right of the window. */
static inline int cx_rem(const CxWin *w, int j) { return w->cap[j] - w->base[j] - w->nb[j]; }
static inline int cx_rem_right(const CxWin *w, int j) {
    return j < w->W - 1 ? cx_rem(w, j + 1) : w->has_out ? cx_rem(w, w->W) : 0;
}

/* Mismatches of o on a cell's constrained sides: xo on those its own column
   owns (bottom, left, a fixed piece above), xr on its right side. The frame
   never mismatches: the cell's class admits only pieces seated on it. */
static inline void cx_mis(const Oriented *o, int b, int l, int rt, int tp, int *xo, int *xr) {
    *xo = (o->bottom != b) + (l != CX_ANY && o->left != l) + (tp != CX_ANY && o->top != tp);
    *xr = rt != CX_ANY && o->right != rt;
}

/* reach[k][r][b]: the highest column k can grow to from height r with colour b
   on top, in a relaxation -- pieces may repeat, and of the neighbours only the
   walls and fixed cells constrain -- so a sound upper bound for the search. */
static void cx_reach(CxWin *w) {
    const int W = w->W;
    for (int k = 0; k < W; k++) {
        for (int b = 0; b < NUM_COLORS_TOTAL; b++) w->reach[k][PUZZLE_SIDE][b] = PUZZLE_SIDE;
        for (int r = PUZZLE_SIDE - 1; r >= 0; r--) {
            const int l  = k ? (w->fixed[r][k-1] ? w->g[r][k-1].right : CX_ANY) : w->wall_l[r];
            const int rt = k < W-1 ? (w->fixed[r][k+1] ? w->g[r][k+1].left : CX_ANY) : w->wall_r[r];
            const int tp = r < PUZZLE_SIDE-1 && w->fixed[r+1][k] ? w->g[r+1][k].bottom : CX_ANY;
            for (int b = 0; b < NUM_COLORS_TOTAL; b++) {
                int best = r;
                if (w->fixed[r][k]) {
                    if (w->g[r][k].bottom == b) best = w->reach[k][r+1][w->g[r][k].top];
                } else if (w->clue_pid[r][k] >= 0) {
                    Oriented o = rh_oriented((uint16_t)w->clue_pid[r][k], w->clue_spin[r][k]);
                    if (!used_test(w->used, o.piece_id) && o.bottom == b && (l == CX_ANY || o.left == l) &&
                        (rt == CX_ANY || o.right == rt) && (tp == CX_ANY || o.top == tp))
                        best = w->reach[k][r+1][o.top];
                } else {
                    const int cl = w->cls[r][k];
                    const Oriented *e = g_cx_ent + g_cx_off[cl][b][l];
                    for (uint32_t i = 0, n = g_cx_cnt[cl][b][l]; i < n && best < PUZZLE_SIDE; i++) {
                        const Oriented *o = &e[i];
                        if ((rt != CX_ANY && o->right != rt) || (tp != CX_ANY && o->top != tp)) continue;
                        if (used_test(w->used, o->piece_id) || used_test(w->clue_bar, o->piece_id)) continue;
                        if (w->reach[k][r+1][o->top] > best) best = w->reach[k][r+1][o->top];
                    }
                }
                w->reach[k][r][b] = (uint8_t)best;
            }
        }
    }
}

/* The reach of cx_reach with m = 1..M mismatches to spend: a cell costs the
   mismatches of its piece against the bottom colour, the walls and fixed
   cells. Sound for the search, which spends at most a column's own budget
   plus its right neighbour's along the column. */
static void cx_reach_breaks(CxWin *w) {
    const int W = w->W;
    for (int m = 1; m <= w->M; m++)
        for (int k = 0; k < W; k++) {
            for (int b = 0; b < NUM_COLORS_TOTAL; b++) w->reachb[k][PUZZLE_SIDE][b][m-1] = PUZZLE_SIDE;
            for (int r = PUZZLE_SIDE - 1; r >= 0; r--) {
                const int l  = k ? (w->fixed[r][k-1] ? w->g[r][k-1].right : CX_ANY) : w->wall_l[r];
                const int rt = k < W-1 ? (w->fixed[r][k+1] ? w->g[r][k+1].left : CX_ANY) : w->wall_r[r];
                const int tp = r < PUZZLE_SIDE-1 && w->fixed[r+1][k] ? w->g[r+1][k].bottom : CX_ANY;
                for (int b = 0; b < NUM_COLORS_TOTAL; b++) {
                    int best = r, xo, xr;
                    if (w->fixed[r][k]) {
                        const int x = w->g[r][k].bottom != b;
                        if (x <= m) best = cx_H(w, k, r+1, w->g[r][k].top, m - x);
                    } else if (w->clue_pid[r][k] >= 0) {
                        Oriented o = rh_oriented((uint16_t)w->clue_pid[r][k], w->clue_spin[r][k]);
                        cx_mis(&o, b, l, rt, tp, &xo, &xr);
                        if (!used_test(w->used, o.piece_id) && xo + xr <= m)
                            best = cx_H(w, k, r+1, o.top, m - xo - xr);
                    } else {
                        const int cl = w->cls[r][k];
                        for (int bb = 0; bb < NUM_COLORS_TOTAL && best < PUZZLE_SIDE; bb++) {
                            const Oriented *e = g_cx_ent + g_cx_off[cl][bb][CX_ANY];
                            for (uint32_t i = 0, n = g_cx_cnt[cl][bb][CX_ANY]; i < n && best < PUZZLE_SIDE; i++) {
                                const Oriented *o = &e[i];
                                cx_mis(o, b, l, rt, tp, &xo, &xr);
                                if (xo + xr > m) continue;
                                if (used_test(w->used, o->piece_id) || used_test(w->clue_bar, o->piece_id)) continue;
                                const int h = cx_H(w, k, r+1, o->top, m - xo - xr);
                                if (h > best) best = h;
                            }
                        }
                    }
                    w->reachb[k][r][b][m-1] = (uint8_t)best;
                }
            }
        }
}

/* Cells row by row from the bottom, left to right; a column's cells bottom-up,
   so the cell below is always decided. A neighbour not decided yet is matched
   when it is placed. Each cell either takes a piece or, at or above its
   column's start height, ends the column there (tried last). */
static void cx_dfs(CxWin *w, int idx) {
    if (w->stop) return;
    if ((++w->nodes & (CHECK_EVERY - 1)) == 0) { cx_clock(w); if (w->stop) return; }
    const int W = w->W;
    while (idx < w->ncell) {
        int r = idx / W, j = idx % W;
        if (w->hgt[j] <= r || w->fixed[r][j]) { idx++; continue; }
        break;
    }
    int v[2 + CX_MAX_W];
    v[1] = -w->breaks;
    for (int k = 0; k < W; k++) v[2 + k] = w->hgt[k];
    if (idx == w->ncell) {
        v[0] = w->placed;
        if (cx_cmp(v, w->best, 2 + W) > 0) {
            memcpy(w->best, v, sizeof(int) * (size_t)(2 + W));
            memcpy(w->bg, w->g, sizeof w->bg);
            memcpy(w->bhas, w->has, sizeof w->bhas);
            w->found = true;
            if (w->placed == w->n_cells && !w->breaks) w->stop = true;   /* every cell, no break */
        }
        return;
    }
    const int r = idx / W, j = idx % W;
    /* Bound: each open column grows to its relaxed reach, filling every
       unfixed cell on the way; one that cannot regain its start height is dead. */
    int rest = 0;
    for (int k = 0; k < W; k++) {
        if (w->hgt[k] != PUZZLE_SIDE) continue;
        const int nr = k < j ? r + 1 : r;
        const int m = w->allow ? cx_rem(w, k) + cx_rem_right(w, k) : 0;
        const int H = cx_H(w, k, nr, nr ? w->g[nr-1][k].top : 0, m);
        if (H < w->h0[k]) return;
        v[2 + k] = H;
        rest += w->free_above[nr][k] - w->free_above[H][k];
    }
    v[0] = w->placed + rest;
    if (cx_cmp(v, w->best, 2 + W) <= 0) return;

    const int b  = r ? w->g[r-1][j].top : 0;
    const int l  = j ? (w->has[r][j-1] ? w->g[r][j-1].right : CX_ANY) : w->wall_l[r];
    const int rt = j < W-1 ? (w->has[r][j+1] ? w->g[r][j+1].left : CX_ANY) : w->wall_r[r];
    const int tp = r < PUZZLE_SIDE-1 && w->has[r+1][j] ? w->g[r+1][j].bottom : CX_ANY;
    const int k  = w->cls[r][j];
    const int ri = j < W-1 ? j + 1 : W;          /* owner of the right side */
    if (w->clue_pid[r][j] >= 0) {
        Oriented o = rh_oriented((uint16_t)w->clue_pid[r][j], w->clue_spin[r][j]);
        int xo, xr;
        cx_mis(&o, b, l, rt, tp, &xo, &xr);
        if (!used_test(w->used, o.piece_id) &&
            (!(xo + xr) || (w->allow && xo <= cx_rem(w, j) && xr <= cx_rem_right(w, j)))) {
            w->g[r][j] = o; w->has[r][j] = true; used_set(w->used, o.piece_id); w->placed++;
            w->nb[j] += xo; w->nb[ri] += xr; w->breaks += xo + xr;
            cx_dfs(w, idx + 1);
            w->nb[j] -= xo; w->nb[ri] -= xr; w->breaks -= xo + xr;
            w->placed--; used_clear(w->used, o.piece_id); w->has[r][j] = false;
        }
    } else {
        /* A cell below its column's start height tries its own piece first:
           the first refill found is the original plus what grows on it. */
        const Oriented *og = r < w->h0[j] ? &w->orig[r][j] : NULL;
        const Oriented *e = g_cx_ent + g_cx_off[k][b][l];
        const uint32_t n = g_cx_cnt[k][b][l];
        for (uint32_t i = 0; i <= n && !w->stop; i++) {
            const Oriented *o;
            if (i == 0) {
                if (!og || og->bottom != b || (l != CX_ANY && og->left != l)) continue;
                o = og;
            } else {
                o = &e[i - 1];
                if (og && o->piece_id == og->piece_id && o->rotation == og->rotation) continue;
            }
            if (rt != CX_ANY && o->right != rt) continue;
            if (tp != CX_ANY && o->top != tp) continue;
            if (used_test(w->used, o->piece_id) || used_test(w->clue_bar, o->piece_id)) continue;
            w->g[r][j] = *o; w->has[r][j] = true; used_set(w->used, o->piece_id); w->placed++;
            cx_dfs(w, idx + 1);
            w->placed--; used_clear(w->used, o->piece_id); w->has[r][j] = false;
        }
        /* Phase B: then the pieces that break a side whose owner has budget
           left, every bottom colour scanned, in index order. */
        const int ro = w->allow ? cx_rem(w, j) : 0, rr = w->allow ? cx_rem_right(w, j) : 0;
        for (int bb = 0; bb < NUM_COLORS_TOTAL && (ro > 0 || rr > 0) && !w->stop; bb++) {
            const Oriented *e = g_cx_ent + g_cx_off[k][bb][CX_ANY];
            for (uint32_t i = 0, n = g_cx_cnt[k][bb][CX_ANY]; i < n && !w->stop; i++) {
                const Oriented *o = &e[i];
                int xo, xr;
                cx_mis(o, b, l, rt, tp, &xo, &xr);
                if (!(xo + xr) || xo > ro || xr > rr) continue;
                if (used_test(w->used, o->piece_id) || used_test(w->clue_bar, o->piece_id)) continue;
                w->g[r][j] = *o; w->has[r][j] = true; used_set(w->used, o->piece_id); w->placed++;
                w->nb[j] += xo; w->nb[ri] += xr; w->breaks += xo + xr;
                cx_dfs(w, idx + 1);
                w->nb[j] -= xo; w->nb[ri] -= xr; w->breaks -= xo + xr;
                w->placed--; used_clear(w->used, o->piece_id); w->has[r][j] = false;
            }
        }
    }
    /* End column j here: never below where it started. */
    if (r >= w->h0[j] && !w->stop) {
        w->hgt[j] = r;
        cx_dfs(w, idx + 1);
        w->hgt[j] = PUZZLE_SIDE;
    }
}

/* Whole-board check in frame space: legal seats, each piece once and, unless
   breaks are allowed, no break. Names the first fault in input coordinates. */
static bool cx_board_ok(char *why, size_t n, bool allow_breaks) {
    uint64_t seen[4] = { 0, 0, 0, 0 };
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int c = 0; c < PUZZLE_SIDE; c++) {
            if (!RH->has[r][c]) continue;
            const Oriented *o = &RH->grid[r][c];
            int ar, ac; frame_to_input(r, c, RH->rot_applied, &ar, &ac);
            if (used_test(seen, o->piece_id)) {
                snprintf(why, n, "piece %u is on the board twice", o->piece_id);
                return false;
            }
            used_set(seen, o->piece_id);
            if (!piece_seats(o, r, c)) {
                snprintf(why, n, "piece %u does not fit cell (%d,%d)", o->piece_id, ar, ac);
                return false;
            }
            if (allow_breaks) continue;
            int nr = -1, nc = -1;
            if (c+1 < PUZZLE_SIDE && RH->has[r][c+1] && o->right != RH->grid[r][c+1].left) { nr = r; nc = c+1; }
            else if (r+1 < PUZZLE_SIDE && RH->has[r+1][c] && o->top != RH->grid[r+1][c].bottom) { nr = r+1; nc = c; }
            if (nr >= 0) {
                int br, bc; frame_to_input(nr, nc, RH->rot_applied, &br, &bc);
                snprintf(why, n, "break at (%d,%d)-(%d,%d)", ar, ac, br, bc);
                return false;
            }
        }
    return true;
}

static int cx_height(int c) {
    int h = 0;
    while (h < PUZZLE_SIDE && RH->has[h][c]) h++;
    return h;
}

/* A board cell the window w at c0 frees (a placed cell that is not fixed). */
static inline bool cx_freed(const CxWin *w, int c0, int r, int c) {
    return w && c >= c0 && c < c0 + w->W && !w->fixed[r][c - c0];
}

/* Breaks column c owns: the left and bottom sides of its pieces. With w, the
   joints touching a cell the window frees are left out. */
static int cx_col_breaks(int c, const CxWin *w, int c0) {
    int n = 0;
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        if (!RH->has[r][c] || cx_freed(w, c0, r, c)) continue;
        if (c > 0 && RH->has[r][c-1] && !cx_freed(w, c0, r, c-1) &&
            RH->grid[r][c-1].right != RH->grid[r][c].left) n++;
        if (r > 0 && RH->has[r-1][c] && !cx_freed(w, c0, r-1, c) &&
            RH->grid[r-1][c].top != RH->grid[r][c].bottom) n++;
    }
    return n;
}

static int cx_board_breaks(void) {
    int n = 0;
    for (int c = 0; c < PUZZLE_SIDE; c++) n += cx_col_breaks(c, NULL, 0);
    return n;
}

typedef struct {
    int      searched, improved, budget, complete, moved, gain, by_break;
    bool     halted;
    uint64_t nodes;
} CxCount;

/* The window at frame column c0, freed: its start heights, the cells that stay
   (above a gap, or a clue piece on its cell), the freed pieces, the walls. */
static void cx_setup(CxWin *w, int c0, const uint64_t clue_bar[4]) {
    const int W = o_W;
    memset(w, 0, sizeof *w);
    w->W = W; w->ncell = PUZZLE_SIDE * W; w->clue_bar = clue_bar;
    memcpy(w->used, RH->placed, sizeof w->used);
    for (int j = 0; j < W; j++) { w->h0[j] = cx_height(c0 + j); w->hgt[j] = PUZZLE_SIDE; }
    for (int r = 0; r < PUZZLE_SIDE; r++)
        for (int j = 0; j < W; j++) {
            const int c = c0 + j;
            int spin = 0;
            const ClueCell *cc = rh_clue_at_frame(r, c, &spin);
            w->clue_pid[r][j] = cc ? (int16_t)cc->piece : -1;
            w->clue_spin[r][j] = (uint8_t)spin;
            w->cls[r][j] = (uint8_t)cx_class(r, c);
            if (!RH->has[r][c]) continue;
            if (r > w->h0[j] || (cc && RH->grid[r][c].piece_id == cc->piece)) {
                w->fixed[r][j] = true; w->has[r][j] = true; w->g[r][j] = RH->grid[r][c];
            } else {
                used_clear(w->used, RH->grid[r][c].piece_id);
                w->orig[r][j] = RH->grid[r][c];
                w->n_freed++;
            }
        }
    for (int j = 0; j < W; j++) {
        w->free_above[PUZZLE_SIDE][j] = 0;
        for (int r = PUZZLE_SIDE - 1; r >= 0; r--)
            w->free_above[r][j] = (uint8_t)(w->free_above[r+1][j] + !w->fixed[r][j]);
        w->n_cells += w->free_above[0][j];
    }
    for (int r = 0; r < PUZZLE_SIDE; r++) {
        w->wall_l[r] = c0 == 0 ? 0 : RH->has[r][c0-1] ? RH->grid[r][c0-1].right : CX_ANY;
        w->wall_r[r] = c0 + W == PUZZLE_SIDE ? 0
                     : RH->has[r][c0+W] ? RH->grid[r][c0+W].left : CX_ANY;
    }
}

/* One window at frame column c0: search, then apply the best refill if it
   places more pieces than were freed. */
static void cx_window(CxWin *w, int c0, const uint64_t clue_bar[4], const Line *L, CxCount *ct) {
    const int W = o_W;
    cx_setup(w, c0, clue_bar);
    /* --breaks N: each column ends with at most max(N, what it holds now). */
    w->has_out = c0 + W < PUZZLE_SIDE;
    int orig_brk = 0, need = 0;
    for (int j = 0; j <= W; j++) {
        if (j == W && !w->has_out) break;
        const int now = cx_col_breaks(c0 + j, NULL, 0);
        w->base[j] = cx_col_breaks(c0 + j, w, c0);
        w->cap[j] = now > g_max_breaks ? now : g_max_breaks;
        orig_brk += now - w->base[j];
    }
    for (int j = 0; j < W; j++) {
        const int m = cx_rem(w, j) + cx_rem_right(w, j);
        if (m > need) need = m;
    }
    w->best[0] = w->n_freed;
    w->best[1] = -orig_brk;
    for (int j = 0; j < W; j++) w->best[2 + j] = w->h0[j];

    cx_reach(w);
    w->t0 = omp_get_wtime();
    cx_dfs(w, 0);                       /* phase A: no new break */
    int best_a[2 + CX_MAX_W];
    memcpy(best_a, w->best, sizeof best_a);
    if (g_max_breaks > 0 && need > 0 && !w->stop) {
        w->M = need < CX_MAX_M ? need : CX_MAX_M;
        cx_reach_breaks(w);
        w->allow = true;
        cx_dfs(w, 0);                   /* phase B: breaks within budget */
    }
    const double sec = omp_get_wtime() - w->t0;
    ct->searched++; ct->nodes += w->nodes;
    if (w->budget) ct->budget++;
    if (w->halted) ct->halted = true;

    int moved = 0, gain = 0;
    if (w->found) {
        gain = w->best[0] - w->n_freed;
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int j = 0; j < W; j++) {
                if (w->fixed[r][j]) continue;
                const int c = c0 + j;
                if (r < w->h0[j] && (!w->bhas[r][j] ||
                    w->bg[r][j].piece_id != RH->grid[r][c].piece_id ||
                    w->bg[r][j].rotation != RH->grid[r][c].rotation)) moved++;
                if (RH->has[r][c]) {
                    used_clear(RH->placed, RH->grid[r][c].piece_id); RH->n_placed--;
                    RH->has[r][c] = false;
                }
            }
        for (int r = 0; r < PUZZLE_SIDE; r++)
            for (int j = 0; j < W; j++) {
                if (w->fixed[r][j] || !w->bhas[r][j]) continue;
                const int c = c0 + j;
                if (used_test(RH->placed, w->bg[r][j].piece_id))
                    fatal("--columns invariant failed: piece %u placed twice", w->bg[r][j].piece_id);
                RH->grid[r][c] = w->bg[r][j]; RH->has[r][c] = true;
                used_set(RH->placed, w->bg[r][j].piece_id); RH->n_placed++;
            }
        char why[160];
        if (!cx_board_ok(why, sizeof why, g_max_breaks > 0))
            fatal("--columns invariant failed on line %u after columns %d..%d: %s",
                  L->line, c0, c0 + W - 1, why);
        int placed_brk = 0;
        for (int j = 0; j <= W && (j < W || w->has_out); j++) {
            const int now = cx_col_breaks(c0 + j, NULL, 0);
            if (now > w->cap[j])
                fatal("--columns invariant failed on line %u: column %d holds %d breaks, at most %d",
                      L->line, c0 + j, now, w->cap[j]);
            placed_brk += now - w->base[j];
        }
        if (placed_brk != -w->best[1])
            fatal("--columns invariant failed on line %u: %d breaks placed, the search counted %d",
                  L->line, placed_brk, -w->best[1]);
        if (cx_cmp(w->best, best_a, 2 + W) != 0) ct->by_break++;
        for (int j = 0; j < W; j++)
            if (cx_height(c0 + j) < w->h0[j])
                fatal("--columns invariant failed on line %u: column %d fell from %d to %d",
                      L->line, c0 + j, w->h0[j], cx_height(c0 + j));
        ct->improved++; ct->moved += moved; ct->gain += gain;
    }
    if (g_verbose) {
        char hb[64] = "", ha[64] = "";
        size_t nb = 0, na = 0;
        for (int j = 0; j < W; j++) {
            nb += (size_t)snprintf(hb + nb, sizeof hb - nb, "%s%d", j ? "," : "", w->h0[j]);
            na += (size_t)snprintf(ha + na, sizeof ha - na, "%s%d", j ? "," : "", cx_height(c0 + j));
        }
        char nn[32], bk[32] = "";
        if (g_max_breaks > 0) snprintf(bk, sizeof bk, " breaks=%d", w->found ? -w->best[1] : orig_brk);
        #pragma omp critical(report)
        printf("[window] line=%u cols=%d-%d heights=%s->%s +%d%s moved=%d nodes=%s sec=%.3f%s\n",
               L->line, c0, c0 + W - 1, hb, ha, gain, bk, moved, fmt_cnt(nn, sizeof nn, w->nodes),
               sec, w->budget ? " BUDGET" : w->halted ? " STOPPED" : "");
    }
}

static struct {
    uint32_t swept, skip, improved, not_started, budget_boards, stopped_boards;
    uint32_t win_searched, win_improved, win_budget, win_complete;
    uint64_t gain, moved, nodes, breaks, win_by_break;
    int      gain_max, breaks_max;
    double   sec;
} g_cx;

typedef struct { UBoard out; bool have; } CxResult;

/* Load an input board into the frame and validate it, with its clue pieces
   in clue_bar. False (reported SKIP, or not started) when it cannot be swept. */
static bool cx_load(Line *L, uint64_t clue_bar[4]) {
    Rh *rh = RH;
    char why[512] = "";
    if (run_stopped()) {
        #pragma omp atomic
        g_cx.not_started++;
        return false;
    }
    int pos[NUM_PIECES], rot[NUM_PIECES];
    ub_arrays(&L->input, pos, rot);
    if (!L->bad[0]) {
        if (g_reverse) mirror_line(pos, rot);
        rh->clue_orient = g_clue_mask ? rh_clue_orient_of(pos, rot) : -1;
        if (g_clue_mask && rh->clue_orient < 0)
            snprintf(why, sizeof why, "the board carries none of the clue pieces the clue flags require");
    }
    memset(rh->has, 0, sizeof rh->has);
    memset(rh->order, 0, sizeof rh->order);
    memset(rh->placed, 0, sizeof rh->placed);
    rh->n_placed = 0; rh->rot_applied = 0;
    for (int pid = 0; pid < NUM_PIECES && !L->bad[0] && !why[0]; pid++) {
        if (pos[pid] == 999) continue;
        int r = pos[pid] / PUZZLE_SIDE, c = pos[pid] % PUZZLE_SIDE;
        if (rh->has[r][c]) {
            snprintf(why, sizeof why, "not a board: two pieces on cell (%d,%d)",
                     r, g_reverse ? PUZZLE_SIDE-1-c : c);
            break;
        }
        rh->grid[r][c] = rh_oriented((uint16_t)pid, (uint8_t)rot[pid]);
        rh->has[r][c] = true;
        used_set(rh->placed, (uint16_t)pid); rh->n_placed++;
    }
    for (int i = 0; i < o_rotate; i++) rotate_cw();
    rh->rot_applied = o_rotate;
    if (!L->bad[0] && !why[0]) cx_board_ok(why, sizeof why, g_max_breaks > 0);

    /* Clue pieces: each enabled one on its own cell or off the board, and
       that cell holding nothing else. */
    memset(clue_bar, 0, 4 * sizeof *clue_bar);
    for (int k = 0; k < CLUE_N && g_clue_mask && !L->bad[0] && !why[0]; k++) {
        if (!clue_on(k)) continue;
        const ClueCell *cc = &g_rh_clue[rh->clue_orient][k];
        const ClueCell *say = &g_clue[rh->clue_orient][k];
        used_set(clue_bar, cc->piece);
        int R, C, S;
        orig_to_frame(cc->row, cc->col, cc->spin, rh->rot_applied, &R, &C, &S);
        bool on_cell = rh->has[R][C] && rh->grid[R][C].piece_id == cc->piece;
        if (rh->has[R][C] && (!on_cell || rh->grid[R][C].rotation != (uint8_t)S))
            snprintf(why, sizeof why, "clue %d does not hold: cell (%d,%d) should hold piece %u turned %u",
                     k, say->row, say->col, cc->piece, say->spin);
        else if (!on_cell && used_test(rh->placed, cc->piece))
            snprintf(why, sizeof why, "clue piece %u is off its cell (%d,%d)", cc->piece, say->row, say->col);
    }

    if (L->bad[0] || why[0]) {
        #pragma omp critical(report)
        {
            printf("[board] line=%u id=%s status=SKIP reason=\"%s\"\n",
                   L->line, L->id, L->bad[0] ? L->bad : why);
            g_cx.skip++;
        }
        return false;
    }
    return true;
}

/* One input board: load it, sweep the windows. */
static void cx_line(uint32_t li, CxResult *res) {
    Rh *rh = RH;
    Line *L = &g_lines[li];
    const double t0 = omp_get_wtime();
    uint64_t clue_bar[4];
    if (!cx_load(L, clue_bar)) return;
    const int p0 = rh->n_placed;
    const int k0 = g_max_breaks > 0 ? cx_board_breaks() : 0;
    CxCount ct; memset(&ct, 0, sizeof ct);
    CxWin *w = xmalloc(sizeof *w);
    const int nwin = o_ncols ? o_ncols : PUZZLE_SIDE - o_W + 1;
    for (int k = 0; k < nwin && !ct.halted; k++) {
        const int c0 = o_ncols ? o_cols[k] : k;
        bool complete = true;
        for (int j = 0; j < o_W && complete; j++) complete = cx_height(c0 + j) == PUZZLE_SIDE;
        if (complete) { ct.complete++; continue; }
        cx_window(w, c0, clue_bar, L, &ct);
    }
    free(w);
    const int k1 = g_max_breaks > 0 ? cx_board_breaks() : 0;

    Snap s; snapshot(&s);
    snap_to_user(&s, &res->out);
    res->out.tag = res->out.placed == NUM_PIECES ? 's' : 'c';
    res->out.pass = 1;
    res->have = true;
    const int gain = res->out.placed - p0;
    const double sec = omp_get_wtime() - t0;
    const char *st = ct.halted ? "STOPPED" : ct.budget ? "BUDGET" : "DONE";
    #pragma omp critical(report)
    {
        char bk[40] = "";
        if (g_max_breaks > 0) snprintf(bk, sizeof bk, " breaks=%d->%d", k0, k1);
        printf("[board] line=%u id=%s status=%s pieces=%d->%d (+%d)%s windows=%d improved=%d "
               "out_of_time=%d complete=%d moved=%d sec=%.2f\n",
               L->line, L->id, st, p0, res->out.placed, gain, bk, ct.searched, ct.improved,
               ct.budget, ct.complete, ct.moved, sec);
        g_cx.breaks += (uint64_t)k1;
        if (k1 > g_cx.breaks_max) g_cx.breaks_max = k1;
        g_cx.win_by_break += (uint64_t)ct.by_break;
        g_cx.swept++;
        if (gain > 0) g_cx.improved++;
        if (ct.budget) g_cx.budget_boards++;
        if (ct.halted) g_cx.stopped_boards++;
        g_cx.gain += (uint64_t)gain;
        if (gain > g_cx.gain_max) g_cx.gain_max = gain;
        g_cx.moved += (uint64_t)ct.moved;
        g_cx.nodes += ct.nodes;
        g_cx.win_searched += (uint32_t)ct.searched;
        g_cx.win_improved += (uint32_t)ct.improved;
        g_cx.win_budget += (uint32_t)ct.budget;
        g_cx.win_complete += (uint32_t)ct.complete;
        g_cx.sec += sec;
        fflush(stdout);
    }
}

/* Boards run one per thread; each sweep is sequential (a window sees the
   windows before it). Rows are written in input order once all are done, so
   the output does not depend on the thread count. */
static void run_columns(void) {
    set_direction(o_reverse);
    cx_build_index();
    CxResult *res = calloc(g_nlines ? g_nlines : 1, sizeof *res);
    if (!res) fatal("out of memory");
    #pragma omp parallel for schedule(dynamic, 1)
    for (uint32_t i = 0; i < g_nlines; i++) {
        RH = g_ctx[omp_get_thread_num()];
        cx_line(i, &res[i]);
    }
    for (uint32_t i = 0; i < g_nlines; i++) {
        if (!res[i].have) continue;
        if (g_max_boards > 0 && g_emitted >= g_max_boards) break;
        char path[16];
        snprintf(path, sizeof path, "%d", res[i].out.placed - g_lines[i].input.placed);
        write_row(&g_lines[i], path, &res[i].out);
    }
    fflush(g_out_fp);
    free(res);
}

/* -- --reflow: every re-tiling of a column window ------------------------------
 * The windows of --columns, freed the same way, are re-tiled exactly: every
 * freed cell (below its column's start height) takes a piece, break-free,
 * from the freed pieces and those off the board, so each variant covers the
 * same cells with the same score. Every variant is written once: one whose
 * changed cells lie in frame columns m..M belongs to the first window of the
 * sweep covering m..M (any covering window finds it, with the same pieces),
 * and the others skip it. --tie_depth D keeps the variants with a changed cell
 * at least D rows below the top of its column; --ties N keeps N per input,
 * taken from the windows in turn. Records go to a file per thread and are
 * written in input order at the end, so the rows do not depend on the thread
 * count (unless a window runs out of time). */

typedef struct { UBoard u; int16_t c0; uint32_t n; } RfRec;
typedef struct { off_t off; uint32_t n; } RfSpan;
typedef struct { int thread; off_t in_off; RfSpan *win; int nwin; bool have; } RfResult;

typedef struct {
    FILE     *fp;
    const Line *L;
    int       c0, k;                    /* window start, its place in the sweep */
    uint32_t  kept;                     /* variants recorded for this window */
    uint64_t  tilings, shallow, owned;  /* variants found; dropped by depth, by owner */
    /* Pruning the variants an earlier window owns: for each earlier window
       overlapping this one, need[] holds this window's columns outside it, of
       which one must change. last[j]: column j's last freed row (-1: none);
       chg[j]: its cells changed so far. */
    uint32_t  need[CX_MAX_LIST];
    int       nneed, last[CX_MAX_W], chg[CX_MAX_W];
} RfSink;

static struct { uint64_t tilings, kept, shallow, owned; uint32_t kept_max; } g_rf;

static inline int win_start(int k) { return o_ncols ? o_cols[k] : k; }

/* A complete re-tiling: keep it if it changed something deep enough that no
   earlier window covers, as a board in the user's orientation. */
static void rf_leaf(CxWin *w, RfSink *s) {
    const int W = w->W;
    int m = -1, M = -1, deep = -1;
    for (int j = 0; j < W; j++)
        for (int r = 0; r < w->h0[j]; r++) {
            if (w->fixed[r][j]) continue;
            if (w->g[r][j].piece_id == w->orig[r][j].piece_id &&
                w->g[r][j].rotation == w->orig[r][j].rotation) continue;
            if (m < 0) m = j;
            M = j;
            if (w->h0[j] - 1 - r > deep) deep = w->h0[j] - 1 - r;
        }
    if (m < 0) return;                  /* the input itself */
    s->tilings++;
    if (deep < (int)g_tie_depth) { s->shallow++; return; }
    const int lo = s->c0 + m, hi = s->c0 + M;
    for (int k = 0; k < s->k; k++) {
        const int c = win_start(k);
        if (c <= lo && hi <= c + W - 1) { s->owned++; return; }
    }
    for (int j = 0; j < W; j++)
        for (int r = 0; r < w->h0[j]; r++)
            if (!w->fixed[r][j]) RH->grid[r][s->c0 + j] = w->g[r][j];
    Snap snap; snapshot(&snap);
    RfRec rec; memset(&rec, 0, sizeof rec);
    snap_to_user(&snap, &rec.u);
    if (rec.u.placed != s->L->input.placed || rec.u.score != s->L->input.score || rec.u.breaks)
        fatal("--reflow invariant failed on line %u: a re-tiling of columns %d..%d has %d pieces, "
              "score %d, %d breaks (the input: %d, %d)", s->L->line, s->c0, s->c0 + W - 1,
              rec.u.placed, rec.u.score, rec.u.breaks, s->L->input.placed, s->L->input.score);
    rec.u.tag = 'r'; rec.u.pass = 1;
    rec.c0 = (int16_t)s->c0; rec.n = s->kept;
    if (fwrite(&rec, sizeof rec, 1, s->fp) != 1) fatal("--reflow: cannot write a temporary record");
    if (++s->kept == g_ties) w->stop = true;     /* --ties N: this window has its N */
}

/* Every column of some need[] mask closed (all its freed cells placed, up to
   cell (r, j) in search order) and unchanged: an earlier window owns the
   rest of this branch. */
static bool rf_owned(const RfSink *s, int r, int j) {
    for (int x = 0; x < s->nneed; x++) {
        bool open = false;
        for (uint32_t m = s->need[x]; m && !open; m &= m - 1) {
            const int b = __builtin_ctz(m);
            open = s->chg[b] || s->last[b] > r || (s->last[b] == r && b > j);
        }
        if (!open) return true;
    }
    return false;
}

/* Every exact re-tiling of the freed cells, row by row from the bottom. */
static void rf_dfs(CxWin *w, RfSink *s, int idx) {
    if (w->stop) return;
    if ((++w->nodes & (CHECK_EVERY - 1)) == 0) { cx_clock(w); if (w->stop) return; }
    const int W = w->W;
    while (idx < w->ncell) {
        const int r = idx / W, j = idx % W;
        if (r >= w->h0[j] || w->fixed[r][j]) { idx++; continue; }
        break;
    }
    if (idx == w->ncell) { rf_leaf(w, s); return; }
    const int r = idx / W, j = idx % W;
    /* Bound: every column must still reach its start height. */
    for (int k = 0; k < W; k++) {
        const int nr = k < j ? r + 1 : r;
        if (nr < w->h0[k] && cx_H(w, k, nr, nr ? w->g[nr-1][k].top : 0, 0) < w->h0[k]) return;
    }
    const int b  = r ? w->g[r-1][j].top : 0;
    const int l  = j ? (w->has[r][j-1] ? w->g[r][j-1].right : CX_ANY) : w->wall_l[r];
    const int rt = j < W-1 ? (w->has[r][j+1] ? w->g[r][j+1].left : CX_ANY) : w->wall_r[r];
    const int tp = r < PUZZLE_SIDE-1 && w->has[r+1][j] ? w->g[r+1][j].bottom : CX_ANY;
    const int k  = w->cls[r][j];
    /* A clue cell below the start height holds its clue piece (cx_load), so
       it is fixed: a freed cell never owes a clue. */
    const Oriented *e = g_cx_ent + g_cx_off[k][b][l];
    for (uint32_t i = 0, n = g_cx_cnt[k][b][l]; i < n && !w->stop; i++) {
        const Oriented *o = &e[i];
        if (rt != CX_ANY && o->right != rt) continue;
        if (tp != CX_ANY && o->top != tp) continue;
        if (used_test(w->used, o->piece_id) || used_test(w->clue_bar, o->piece_id)) continue;
        const int d = o->piece_id != w->orig[r][j].piece_id || o->rotation != w->orig[r][j].rotation;
        s->chg[j] += d;
        if (r != s->last[j] || !rf_owned(s, r, j)) {
            w->g[r][j] = *o; w->has[r][j] = true; used_set(w->used, o->piece_id);
            rf_dfs(w, s, idx + 1);
            used_clear(w->used, o->piece_id); w->has[r][j] = false;
        }
        s->chg[j] -= d;
    }
}

/* One input board: its own record, then every window's variants. */
static void rf_line(uint32_t li, RfResult *res, FILE *fp) {
    Line *L = &g_lines[li];
    const double t0 = omp_get_wtime();
    uint64_t clue_bar[4];
    if (!cx_load(L, clue_bar)) return;
    const int W = o_W;
    const int nwin = o_ncols ? o_ncols : PUZZLE_SIDE - W + 1;
    RfRec in; memset(&in, 0, sizeof in);
    in.u = L->input; in.u.tag = 'i'; in.u.pass = 1;
    res->in_off = ftello(fp);
    if (fwrite(&in, sizeof in, 1, fp) != 1) fatal("--reflow: cannot write a temporary record");
    res->win = calloc((size_t)nwin, sizeof *res->win);
    if (!res->win) fatal("out of memory");
    res->nwin = nwin; res->thread = omp_get_thread_num(); res->have = true;
    CxWin *w = xmalloc(sizeof *w);
    RfSink s; memset(&s, 0, sizeof s);
    s.fp = fp; s.L = L;
    int searched = 0, budget = 0;
    bool halted = false;
    uint64_t nodes = 0, kept = 0;
    for (int k = 0; k < nwin && !halted; k++) {
        const int c0 = win_start(k);
        const uint64_t t_before = s.tilings, sh_before = s.shallow, ow_before = s.owned;
        cx_setup(w, c0, clue_bar);
        cx_reach(w);
        s.c0 = c0; s.k = k; s.kept = 0; s.nneed = 0;
        for (int x = 0; x < k; x++) {
            const int c = win_start(x);
            uint32_t m = 0;
            for (int j = 0; j < W; j++) if (c0 + j < c || c0 + j > c + W - 1) m |= 1u << j;
            if (m != (1u << W) - 1u) s.need[s.nneed++] = m;   /* overlapping */
        }
        for (int j = 0; j < W; j++) {
            s.chg[j] = 0; s.last[j] = -1;
            for (int r = 0; r < w->h0[j]; r++) if (!w->fixed[r][j]) s.last[j] = r;
        }
        res->win[k].off = ftello(fp);
        w->t0 = omp_get_wtime();
        if (!rf_owned(&s, -1, W)) rf_dfs(w, &s, 0);
        for (int j = 0; j < W; j++)             /* the input again */
            for (int r = 0; r < w->h0[j]; r++)
                if (!w->fixed[r][j]) RH->grid[r][c0 + j] = w->orig[r][j];
        res->win[k].n = s.kept;
        kept += s.kept; nodes += w->nodes; searched++;
        if (w->budget) budget++;
        if (w->halted) halted = true;
        if (g_verbose) {
            char hb[64] = "", nn[32];
            size_t nb = 0;
            for (int j = 0; j < W; j++)
                nb += (size_t)snprintf(hb + nb, sizeof hb - nb, "%s%d", j ? "," : "", w->h0[j]);
            #pragma omp critical(report)
            printf("[window] line=%u cols=%d-%d heights=%s variants=%" PRIu64 " kept=%u "
                   "too_shallow=%" PRIu64 " earlier_window=%" PRIu64 " nodes=%s sec=%.3f%s\n",
                   L->line, c0, c0 + W - 1, hb, s.tilings - t_before, s.kept, s.shallow - sh_before,
                   s.owned - ow_before, fmt_cnt(nn, sizeof nn, w->nodes), omp_get_wtime() - w->t0,
                   w->budget ? " BUDGET" : w->halted ? " STOPPED" : "");
        }
    }
    free(w);
    const double sec = omp_get_wtime() - t0;
    const char *st = halted ? "STOPPED" : budget ? "BUDGET" : "DONE";
    #pragma omp critical(report)
    {
        printf("[board] line=%u id=%s status=%s pieces=%d score=%d windows=%d out_of_time=%d "
               "variants=%" PRIu64 " kept=%" PRIu64 " sec=%.2f\n", L->line, L->id, st, L->input.placed,
               L->input.score, searched, budget, s.tilings, kept, sec);
        g_cx.swept++;
        if (budget) g_cx.budget_boards++;
        if (halted) g_cx.stopped_boards++;
        g_cx.win_searched += (uint32_t)searched;
        g_cx.win_budget += (uint32_t)budget;
        g_cx.nodes += nodes;
        g_cx.sec += sec;
        g_rf.tilings += s.tilings; g_rf.shallow += s.shallow; g_rf.owned += s.owned; g_rf.kept += kept;
        fflush(stdout);
    }
}

static void rf_read(FILE *fp, off_t off, RfRec *rec) {
    if (fseeko(fp, off, SEEK_SET) != 0 || fread(rec, sizeof *rec, 1, fp) != 1)
        fatal("--reflow: cannot read a temporary record back");
}

static void rf_write(uint32_t li, const RfRec *rec, uint32_t *n) {
    char path[32] = "";
    if (rec->u.tag == 'r') snprintf(path, sizeof path, "%d_%u", rec->c0, rec->n);
    const uint64_t before = g_emitted;
    write_row(&g_lines[li], path, &rec->u);
    if (rec->u.tag == 'r' && g_emitted > before) (*n)++;
}

/* Boards run one per thread, each thread's records in a file of its own
   (beside the output, removed at once). Then each input in order: its own
   row, and its variants -- all of them, or with --ties N the windows in turn
   (each one's first, then each one's second, ..) until N are written. */
static void run_reflow(void) {
    set_direction(o_reverse);
    cx_build_index();
    FILE **tf = xmalloc((size_t)g_nthreads * sizeof *tf);
    for (int t = 0; t < g_nthreads; t++) {
        char tmpl[PATH_MAX];
        int n = snprintf(tmpl, sizeof tmpl, "%s/.E555_reflow_XXXXXX", g_out_dir);
        if (n < 0 || (size_t)n >= sizeof tmpl) fatal("--reflow: output directory path is too long");
        int fd = mkstemp(tmpl);
        if (fd < 0) fatal("--reflow: cannot create a temporary file in %s: %s", g_out_dir, strerror(errno));
        unlink(tmpl);
        tf[t] = fdopen(fd, "w+b");
        if (!tf[t]) fatal("--reflow: cannot open a temporary file: %s", strerror(errno));
    }
    RfResult *res = calloc(g_nlines ? g_nlines : 1, sizeof *res);
    if (!res) fatal("out of memory");
    #pragma omp parallel for schedule(dynamic, 1)
    for (uint32_t i = 0; i < g_nlines; i++) {
        RH = g_ctx[omp_get_thread_num()];
        rf_line(i, &res[i], tf[omp_get_thread_num()]);
    }
    for (int t = 0; t < g_nthreads; t++) fflush(tf[t]);
    RfRec rec;
    for (uint32_t i = 0; i < g_nlines; i++) {
        RfResult *R = &res[i];
        if (!R->have) continue;
        FILE *fp = tf[R->thread];
        uint32_t n = 0;
        if (!(g_max_boards > 0 && g_emitted >= g_max_boards)) { rf_read(fp, R->in_off, &rec); rf_write(i, &rec, &n); }
        if (!g_ties) {
            for (int k = 0; k < R->nwin; k++)
                for (uint32_t x = 0; x < R->win[k].n && !(g_max_boards > 0 && g_emitted >= g_max_boards); x++) {
                    rf_read(fp, R->win[k].off + (off_t)x * (off_t)sizeof rec, &rec);
                    rf_write(i, &rec, &n);
                }
        } else {
            bool more = true;
            for (uint32_t x = 0; more && n < g_ties; x++) {
                more = false;
                for (int k = 0; k < R->nwin && n < g_ties; k++) {
                    if (x >= R->win[k].n || (g_max_boards > 0 && g_emitted >= g_max_boards)) continue;
                    more = true;
                    rf_read(fp, R->win[k].off + (off_t)x * (off_t)sizeof rec, &rec);
                    rf_write(i, &rec, &n);
                }
            }
        }
        if (n > g_rf.kept_max) g_rf.kept_max = n;
        free(R->win);
    }
    fflush(g_out_fp);
    for (int t = 0; t < g_nthreads; t++) fclose(tf[t]);
    free(tf); free(res);
}

/* The input side a frame line of cells lies on, e.g. frame row 0. */
static const char *cx_side(int R0, int C0, int R1, int C1) {
    int a, b, c, d;
    frame_to_orig(R0, C0, o_rotate, &a, &b); frame_to_orig(R1, C1, o_rotate, &c, &d);
    if (o_reverse) { b = PUZZLE_SIDE-1-b; d = PUZZLE_SIDE-1-d; }
    if (a == c) return a == 0 ? "BOTTOM" : "TOP";
    return b == 0 ? "LEFT" : "RIGHT";
}

/* --columns a,b,..: the window starts (frame columns), in search order. */
static void parse_columns_list(const char *v) {
    o_ncols = 0;
    for (const char *p = v;; p++) {
        if (*p < '0' || *p > '9') fatal("--columns: empty entry in \"%s\" (write e.g. 3,4)", v);
        if (o_ncols == CX_MAX_LIST) fatal("--columns: more than %d windows in the list", CX_MAX_LIST);
        char *end;
        long x = strtol(p, &end, 10);
        if (x > PUZZLE_SIDE) fatal("--columns: window %ld is not a column", x);
        o_cols[o_ncols++] = (int)x;
        p = end;
        if (!*p) break;
    }
}

static const char *columns_list(void) {
    static char buf[4 * CX_MAX_LIST + 1];
    size_t n = 0;
    buf[0] = '\0';
    for (int k = 0; k < o_ncols; k++)
        n += (size_t)snprintf(buf + n, sizeof buf - n, k ? ",%d" : "%d", o_cols[k]);
    return buf;
}

static void print_columns_cfg(void) {
    char wins[4 * CX_MAX_LIST + 32];
    if (o_ncols) snprintf(wins, sizeof wins, "%s (listed, in this order)", columns_list());
    else snprintf(wins, sizeof wins, "0..%d one column apart", PUZZLE_SIDE - o_W);
    printf("[cfg] columns: W=%d, windows at frame columns %s; rotate=%d %s: "
           "the columns grow up from the input's %s edge, frame column 0 is at its %s edge\n",
           o_W, wins, o_rotate == 3 ? -1 : o_rotate, o_reverse ? "CW" : "CCW",
           cx_side(0, 0, 0, PUZZLE_SIDE-1), cx_side(0, 0, PUZZLE_SIDE-1, 0));
    printf("[cfg] time_limit=");
    if (g_config_time_sec > 0) printf("%gs per window", g_config_time_sec); else printf("none");
    printf(" wall_time=");
    if (g_max_wall_sec > 0) printf("%gs", g_max_wall_sec); else printf("none");
    printf(" max_emitted=");
    if (g_max_boards) printf("%" PRIu64 "\n", g_max_boards); else printf("none\n");
    if (g_max_breaks > 0)
        printf("[cfg] breaks: at most %d per column, on the left or bottom side of its pieces\n", g_max_breaks);
    printf("[cfg] threads=%d (one board per thread)", g_nthreads);
    if (g_clue_mask) printf(" clues=%s%s", g_clue_mask & CLUE_CENTER ? "center" : "",
                            (g_clue_mask & CLUE_CORNERS) ? (g_clue_mask & CLUE_CENTER ? "+corners" : "corners") : "");
    printf("\n\n");
}

static void print_reflow_cfg(void) {
    char wins[4 * CX_MAX_LIST + 32];
    if (o_ncols) snprintf(wins, sizeof wins, "%s (listed, in this order)", columns_list());
    else snprintf(wins, sizeof wins, "0..%d one column apart", PUZZLE_SIDE - o_W);
    printf("[cfg] reflow: W=%d, windows at frame columns %s; rotate=%d %s: the columns grow up from "
           "the input's %s edge, frame column 0 is at its %s edge\n",
           o_W, wins, o_rotate == 3 ? -1 : o_rotate, o_reverse ? "CW" : "CCW",
           cx_side(0, 0, 0, PUZZLE_SIDE-1), cx_side(0, 0, PUZZLE_SIDE-1, 0));
    printf("[cfg] every break-free re-tiling of a window's cells (same cells, same score), each "
           "board once; ties=");
    if (g_ties) printf("%u per input (the windows in turn)", g_ties); else printf("all");
    printf(" tie_depth=%u (a changed cell at least that many rows below its column's top)\n", g_tie_depth);
    printf("[cfg] time_limit=");
    if (g_config_time_sec > 0) printf("%gs per window", g_config_time_sec); else printf("none");
    printf(" wall_time=");
    if (g_max_wall_sec > 0) printf("%gs", g_max_wall_sec); else printf("none");
    printf(" max_emitted=");
    if (g_max_boards) printf("%" PRIu64 "\n", g_max_boards); else printf("none\n");
    printf("[cfg] threads=%d (one board per thread)", g_nthreads);
    if (g_clue_mask) printf(" clues=%s%s", g_clue_mask & CLUE_CENTER ? "center" : "",
                            (g_clue_mask & CLUE_CORNERS) ? (g_clue_mask & CLUE_CENTER ? "+corners" : "corners") : "");
    printf("\n\n");
}

static void print_reflow_summary(double wall) {
    char b1[32], b2[32], b3[32];
    printf("\n================= run summary =================\n");
    printf("[sum] boards: %u read, %u swept, %u skipped", g_nlines, g_cx.swept, g_cx.skip);
    if (g_cx.not_started) printf(", %u not started (stopped)", g_cx.not_started);
    printf("\n");
    printf("[sum] variants: %" PRIu64 " found, %" PRIu64 " too shallow (--tie_depth %u), %" PRIu64
           " left to an earlier window, %" PRIu64 " kept\n", g_rf.tilings, g_rf.shallow, g_tie_depth,
           g_rf.owned, g_rf.kept);
    printf("[sum] windows: %u searched, %u out of time (--time_limit, the variants found kept)\n",
           g_cx.win_searched, g_cx.win_budget);
    if (g_cx.stopped_boards) printf("[sum] %u board(s) stopped mid-sweep (written as far as they got)\n",
                                    g_cx.stopped_boards);
    printf("[sum] time: wall %s; summed over boards %s; nodes %s\n", fmt_dur(b1, sizeof b1, wall),
           fmt_dur(b2, sizeof b2, g_cx.sec), fmt_cnt(b3, sizeof b3, g_cx.nodes));
    printf("[sum] written: %" PRIu64 " board(s) (%" PRIu64 " inputs, %" PRIu64 " variants, at most %u "
           "for one input) to %s\n", g_emitted, g_stats.emit_input, g_stats.emit_reflow,
           g_rf.kept_max, g_out_path);
    if (g_stats.emit_twin)
        printf("[sum] not written: %" PRIu64 " repeat(s) of a board already written (from another input)\n",
               g_stats.emit_twin);
    print_time_stamp("ended", wall);
    fflush(stdout);
}

static void print_columns_summary(double wall) {
    char b1[32], b2[32], b3[32];
    printf("\n================= run summary =================\n");
    printf("[sum] boards: %u read, %u swept, %u skipped", g_nlines, g_cx.swept, g_cx.skip);
    if (g_cx.not_started) printf(", %u not started (stopped)", g_cx.not_started);
    printf("\n");
    printf("[sum] gain: %u of %u swept boards gained pieces, +%" PRIu64 " in all (mean %+.2f, max +%d)\n",
           g_cx.improved, g_cx.swept, g_cx.gain,
           g_cx.swept ? (double)g_cx.gain / g_cx.swept : 0.0, g_cx.gain_max > 0 ? g_cx.gain_max : 0);
    printf("[sum] windows: %u searched, %u improved, %u out of time (--time_limit, best so far kept), "
           "%u skipped (already complete); %" PRIu64 " pieces moved below the start heights\n",
           g_cx.win_searched, g_cx.win_improved, g_cx.win_budget, g_cx.win_complete, g_cx.moved);
    if (g_max_breaks > 0)
        printf("[sum] breaks (at most %d per column): %" PRIu64 " on the swept boards (mean %.2f, max %d); "
               "%" PRIu64 " windows did better with breaks than without\n", g_max_breaks, g_cx.breaks,
               g_cx.swept ? (double)g_cx.breaks / g_cx.swept : 0.0, g_cx.breaks_max, g_cx.win_by_break);
    if (g_cx.stopped_boards) printf("[sum] %u board(s) stopped mid-sweep (written as far as they got)\n",
                                    g_cx.stopped_boards);
    printf("[sum] time: wall %s; summed over boards %s; nodes %s (%.0f M/s of wall time)\n",
           fmt_dur(b1, sizeof b1, wall), fmt_dur(b2, sizeof b2, g_cx.sec),
           fmt_cnt(b3, sizeof b3, g_cx.nodes), wall > 0 ? (double)g_cx.nodes / wall / 1e6 : 0.0);
    printf("[sum] written: %" PRIu64 " board(s) (%" PRIu64 " complete) to %s\n",
           g_emitted, g_stats.emit_solved, g_out_path);
    if (g_emitted)
        printf("[sum] best: %d pieces, score %d (%s)\n", g_stats.best_placed, g_stats.best_score, g_stats.best_id);
    print_time_stamp("ended", wall);
    fflush(stdout);
}

/* -- Summary ------------------------------------------------------------------ */

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void print_summary(double wall) {
    char b1[32], b2[32], b3[32], b4[32];
    printf("\n================= run summary =================\n");
    printf("[sum] boards: %u read, %u searched, %u duplicate, %u skipped",
           g_nlines, g_stats.searched, g_stats.dup, g_stats.skip);
    if (g_stats.skip) {
        static const char *nm[4] = { "kept cell empty", "break in kept region", "piece misfit", "other" };
        printf(" (");
        bool first = true;
        for (int k = 0; k < 4; k++)
            if (g_stats.skip_why[k]) { printf("%s%s %u", first ? "" : ", ", nm[k], g_stats.skip_why[k]); first = false; }
        printf(")");
    }
    printf("\n");
    printf("[sum] searches: %u done, %u out of time (--time_limit), %u stopped",
           g_stats.done, g_stats.budget, g_stats.stopped);
    if (o_passes > 1)
        printf("; later passes: %u with --hold_band, %u unusable, %u duplicate",
               g_stats.hold_passes, g_stats.later_skip, g_stats.later_dup);
    printf("\n");
    if (o_passes > 1) {
        uint32_t per[MAX_PASSES + 1] = { 0 };
        for (uint32_t i = 0; i < g_njobs; i++) if (g_jobs[i].ran) per[g_jobs[i].pass]++;
        printf("[sum] searches per pass:");
        for (int p = 1; p <= o_passes; p++) printf(" %d:%u", p, per[p]);
        printf(" (each later search starts from one tie of the pass before)\n");
    }
    if (g_nfound) {
        uint64_t *f = xmalloc(g_nfound * sizeof *f), *a = xmalloc(g_nfound * sizeof *a);
        for (uint32_t i = 0; i < g_nfound; i++) { f[i] = g_found[i]; a[i] = g_apart[i]; }
        qsort(f, g_nfound, sizeof *f, cmp_u64); qsort(a, g_nfound, sizeof *a, cmp_u64);
        uint32_t m = g_nfound / 2, q = (uint32_t)(0.9 * (g_nfound - 1));
        printf("[sum] ties per search: found median %" PRIu64 ", 90%% %" PRIu64 ", max %" PRIu64
               "; apart by --tie_depth %u: median %" PRIu64 ", 90%% %" PRIu64 ", max %" PRIu64
               "; %u of %u searches had more than --ties %u apart\n",
               f[m], f[q], f[g_nfound - 1], g_tie_depth, a[m], a[q], a[g_nfound - 1],
               g_apart_over, g_nfound, g_ties);
        free(f); free(a);
    }
    if (g_stats.searched)
        printf("[sum] result vs input: %u gained pieces, %u equal, %u fell short\n",
               g_stats.gain_pos, g_stats.gain_zero, g_stats.gain_neg);
    bool any_stuck = false;
    for (int r = 1; r < NRD; r++) any_stuck |= g_stats.stuck_round[r] != 0;
    if (any_stuck) {
        printf("[sum] searches that never completed round:");
        for (int r = 1; r < NRD; r++) if (g_stats.stuck_round[r]) printf(" %d:%u", r, g_stats.stuck_round[r]);
        printf("\n");
    }
    if (o_trim == TRIM_AUTO && g_stats.searched) {
        const double n = g_stats.searched;
        printf("[sum] --trim per board: %.1f beams, %.1f sets of sides 1-3 completed; result from the "
               "first beam: %u, from a later one: %u; ended by:", (double)g_stats.trim_beams / n,
               (double)g_stats.trim_sides / n, g_stats.trim_from[0], g_stats.trim_from[1]);
        for (int k = 0, c = 0; k < 4; k++)
            if (g_stats.trim_stop[k]) printf("%s %s %u", c++ ? "," : "", k_trim_stop[k], g_stats.trim_stop[k]);
        printf("\n");
    }
    printf("[sum] databases: %u built, %u filtered from %u shared by a family, %u reused\n",
           g_stats.db_how[1], g_stats.db_how[2] + g_stats.db_how[3], g_stats.db_how[3], g_stats.db_how[0]);
    printf("[sum] time: wall %s; summed over searches: databases %s, searches %s; "
           "nodes %s (%.0f M/s of wall time)\n",
           fmt_dur(b1, sizeof b1, wall), fmt_dur(b2, sizeof b2, g_stats.db_sec),
           fmt_dur(b3, sizeof b3, g_stats.search_sec), fmt_cnt(b4, sizeof b4, g_stats.nodes),
           wall > 0 ? (double)g_stats.nodes / wall / 1e6 : 0.0);
    printf("[sum] written: %" PRIu64 " board(s)", g_emitted);
    if (g_emitted)
        printf(" (%" PRIu64 " deepest, %" PRIu64 " complete, %" PRIu64 " hold-join, %" PRIu64 " break-fill, "
               "%" PRIu64 " input kept)", g_stats.emit_deepest, g_stats.emit_solved, g_stats.emit_joined,
               g_stats.emit_filled, g_stats.emit_input);
    printf(" to %s\n", g_out_path);
    if (g_stats.emit_below || g_stats.emit_twin)
        printf("[sum] not written: %" PRIu64 " result(s) scoring below their input%s, %" PRIu64
               " repeat(s) of a board already written\n", g_stats.emit_below,
               g_stats.emit_below ? " (its input is written instead when nothing else reaches it)" : "",
               g_stats.emit_twin);
    if (g_emitted)
        printf("[sum] best: %d pieces, score %d (%s)\n", g_stats.best_placed, g_stats.best_score, g_stats.best_id);
    print_time_stamp("ended", wall);
    fflush(stdout);
}

/* -- Usage and entry point ------------------------------------------------------ */

static const char *k_usage =
"E555_roundhouse -- exact width-W border-strip search around a kept core\n"
"\n"
"  bin/E555_roundhouse seed.txt boards.csv output.csv [options]\n"
"\n"
"GEOMETRY\n"
"  --rounds N             1..4 sides searched, one per rotation (default 3);\n"
"                         4 keeps only the centred core (rows and columns\n"
"                         W..15-W) and re-tiles the whole ring around it\n"
"  --strip_width W        2..5; 0 takes the narrowest usable W (default 4)\n"
"  --rotate K             -3..3 quarter-turns before the cut (default 1; with\n"
"                         --trim: the final side is each board's emptiest one)\n"
"  --ccw | --cw           spiral direction of pass 1 (default CCW)\n"
"  --hold_band            rounds 1..3: keep the occupied far half of the final\n"
"                         side and search the near half up to it\n"
"  --keep_base            4 rounds: also keep the W pieces at the bottom of\n"
"                         round 1's strip (W-1 edges and the corner) when they\n"
"                         are all there and matched; round 1 grows from them,\n"
"                         round 4 lifts the W x W block they end in and searches\n"
"                         it again from the corner (--one_end, --stop_row: ends\n"
"                         on it; else the board starts open)\n"
"  --one_end              grow the final side from its start only (default:\n"
"                         from every node, also back from its closing corner;\n"
"                         the pieces of both ends count)\n"
"  --no_edge              ignore the frame: the 60 edge and corner pieces are\n"
"                         taken off each board and their cells stay empty, and\n"
"                         a side of W is W-1 layers of inner pieces (W = 2:\n"
"                         one). pieces= counts inner pieces, 196 = all.\n"
"                         Turns --emit_any on\n"
"  --stop_row R           end the final side at frame level R (0..15)\n"
"  --BL/--BR/--TL/--TR P  pin an input-board corner piece\n"
"\n"
"SEARCH\n"
"  --passes N             passes (default 1; rounds 1..3). Each later pass\n"
"                         searches again from every tie of the pass before (up\n"
"                         to ties^N boards per input), reverses the spiral and\n"
"                         keeps the final side, with --hold_band. A branch stops\n"
"                         after 2 passes without gain\n"
"  --trim [N]             4 rounds: sample. Rounds 1..3 are a beam that keeps\n"
"                         the best boards per level by their colours, and round\n"
"                         4 is exact from each set of sides 1-3 it completes.\n"
"                         Alone: beam after beam, each finding other sides (the\n"
"                         first keeps the board's own), until --time_limit, or\n"
"                         until no new sides complete. With N: one beam of N\n"
"                         boards. At --strip_width 5 all threads share one\n"
"                         database (about 4 GB)\n"
"  --ties N               boards kept per search at its deepest reach (default\n"
"                         1): the first found, then each time the one farthest\n"
"                         (most pieces placed differently) from those kept\n"
"  --tie_depth N          kept ties differ at least N chain levels behind the\n"
"                         newest placement (default 2)\n"
"  --time_limit S         seconds per search (default 600, with a bare --trim\n"
"                         180; 0=none)\n"
"  --wall_time S          seconds for the whole run (default 0=none)\n"
"  --max_emitted N        stop after N written boards (default 0=none)\n"
"  --emit_any             write each search's results even when they score\n"
"                         below its input (default: such results are dropped,\n"
"                         and a searched board none of whose results reaches\n"
"                         its score is written unchanged, tag i)\n"
"  --breaks B             also write the best board greedily completed with\n"
"                         at most B breaks\n"
"  --clue_center          require the published center clue\n"
"  --clue_corners         require the four published corner clues\n"
"\n"
"COLUMNS (instead of the strip search)\n"
"  --columns [a,b,..]     slide a window of --strip_width columns (default 3)\n"
"                         across the frame, one column at a time, and refill\n"
"                         it from the bottom with the freed and unplaced\n"
"                         pieces; no column may end lower than it started.\n"
"                         The best refill (most pieces, then the tallest\n"
"                         columns from the left) replaces the window only when\n"
"                         it places more. One board per input. Defaults here:\n"
"                         --rotate 0, --time_limit 10 per window. Refuses the\n"
"                         strip flags (--rounds --passes --ties --tie_depth\n"
"                         --hold_band --stop_row --emit_any, corner pins).\n"
"                         With a list, only the windows starting at frame\n"
"                         columns a, b, .. (0..16-W), in that order, repeats\n"
"                         allowed; e.g. --columns 3,4 searches 3-5, then 4-6\n"
"  --breaks N             with --columns: each column may hold N breaks, on\n"
"                         the left or bottom side of its pieces (N = 1: at\n"
"                         most 16 per board); a refill without new breaks is\n"
"                         searched first, then one with them (same time limit)\n"
"\n"
"REFLOW (instead of the strip search)\n"
"  --reflow [a,b,..]      free the windows of --columns (same defaults and\n"
"                         list) and write every break-free re-tiling of their\n"
"                         cells with the freed and unplaced pieces: same cells,\n"
"                         same score. The input is written first (tag i), then\n"
"                         its variants (tag r), each distinct board once.\n"
"                         --ties N: at most N variants per input, the windows\n"
"                         in turn (default: all); --tie_depth D: only variants\n"
"                         changing a cell D or more rows below its column's top\n"
"                         (default 0). --time_limit per window (default none)\n"
"\n"
"INPUT / OUTPUT\n"
"  output.csv             replaced at startup; outputs.txt is written beside it\n"
"  --start_row N          first data row (default 0)\n"
"  --num_rows N           rows to process; 0 means through EOF\n"
"  --threads N            threads (default: all). With at least N boards each\n"
"                         thread searches its own board; with fewer, each\n"
"                         board's search is split over all threads\n"
"  --verbose              per-round, oracle, database lines and a progress line\n"
"                         every minute\n"
"  --print_cmd            print the normalized invocation\n";

static int corner_index(const char *flag) {
    if (!strcmp(flag, "--BL")) return 0;
    if (!strcmp(flag, "--BR")) return 1;
    if (!strcmp(flag, "--TL")) return 2;
    if (!strcmp(flag, "--TR")) return 3;
    return -1;
}

/* Options this tool no longer has get a sentence, not a bare "unknown". The
   names live in an array so the flag check does not take them for live flags. */
static void reject_removed_flag(const char *a) {
    static const char *gone[][2] = {
        { "--out_dir", "give output.csv as the third positional argument" },
        { "--no_transition_cache", "the cache is always on" },
        { "--shard_count", "run one process with more --threads instead" },
        { "--shard_index", "run one process with more --threads instead" },
        { "--target_ties", "use --ties" },
        { "--stop_after", "use --stop_row" },
        { "--max_nodes", "use --time_limit" },
        { NULL, NULL } };
    for (int k = 0; gone[k][0]; k++)
        if (!strcmp(a, gone[k][0])) fatal("%s was removed: %s", a, gone[k][1]);
}

/* Flags of the strip search that --columns refuses. Kept in an array, like the
   removed flags above, so the flag check reads only the parser's literals. */
static bool strip_only_flag(const char *a) {
    static const char *strip[] = { "--rounds", "--passes", "--ties", "--tie_depth", "--hold_band",
                                   "--stop_row", "--BL", "--BR", "--TL", "--TR", "--emit_any",
                                   "--keep_base", "--trim", "--one_end", "--no_edge", NULL };
    for (int k = 0; strip[k]; k++) if (!strcmp(a, strip[k])) return true;
    return false;
}

static void print_cmd(const char *a0, const char *seed_path, const char *csv_path,
                      const char *out_path) {
    static const char *corner[4] = { "--BL", "--BR", "--TL", "--TR" };
    printf("[cmd] %s %s %s %s %s", a0, seed_path, csv_path, out_path, o_reverse ? "--cw" : "--ccw");
    if (o_columns || o_reflow) {
        printf(" %s%s%s --strip_width %d --rotate %d", o_reflow ? "--reflow" : "--columns",
               o_ncols ? " " : "", o_ncols ? columns_list() : "", o_W, o_rotate == 3 ? -1 : o_rotate);
        if (o_reflow) printf(" --ties %u --tie_depth %u", g_ties, g_tie_depth);
        if (g_verbose) printf(" --verbose");
        if (g_print_cmd) printf(" --print_cmd");
        if (g_clue_mask & CLUE_CENTER) printf(" --clue_center");
        if (g_clue_mask & CLUE_CORNERS) printf(" --clue_corners");
        if (g_max_breaks > 0) printf(" --breaks %d", g_max_breaks);
        printf(" --start_row %u --num_rows %u --max_emitted %" PRIu64
               " --time_limit %g --wall_time %g --threads %d\n", o_line_first, o_line_count,
               g_max_boards, g_config_time_sec, g_max_wall_sec, g_nthreads);
        return;
    }
    if (o_hold_band) printf(" --hold_band");
    if (o_keep_base) printf(" --keep_base");
    if (o_one_end) printf(" --one_end");
    if (o_no_edge) printf(" --no_edge");
    if (o_trim == TRIM_AUTO) printf(" --trim");
    else if (o_trim) printf(" --trim %u", o_trim);
    if (o_emit_any) printf(" --emit_any");
    if (g_verbose) printf(" --verbose");
    if (g_print_cmd) printf(" --print_cmd");
    if (g_clue_mask & CLUE_CENTER) printf(" --clue_center");
    if (g_clue_mask & CLUE_CORNERS) printf(" --clue_corners");
    for (int k = 0; k < 4; k++)
        if (g_pin_corner[k] >= 0) printf(" %s %d", corner[k], g_pin_corner[k]);
    printf(" --start_row %u --num_rows %u", o_line_first, o_line_count);
    printf(" --rounds %d --strip_width %d --passes %d", o_rounds, o_W, o_passes);
    if (!o_trim || o_rotate_set) printf(" --rotate %d", o_rotate == 3 ? -1 : o_rotate);
    if (g_stop_level >= 0) printf(" --stop_row %d", g_stop_level);
    printf(" --ties %u --tie_depth %u --breaks %d --max_emitted %" PRIu64,
           g_ties, g_tie_depth, g_max_breaks, g_max_boards);
    printf(" --time_limit %g --wall_time %g --threads %d\n",
           g_config_time_sec, g_max_wall_sec, g_nthreads);
}

static int cli_int(const char *opt, const char *s) {
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end != '\0' || v < INT_MIN || v > INT_MAX)
        fatal("%s expects an integer, got '%s'", opt, s);
    return (int)v;
}

static uint64_t cli_u64(const char *opt, const char *s) {
    if (*s == '-') fatal("%s expects a non-negative integer, got '%s'", opt, s);
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || end == s || *end != '\0')
        fatal("%s expects a non-negative integer, got '%s'", opt, s);
    return (uint64_t)v;
}

static uint32_t cli_u32(const char *opt, const char *s) {
    uint64_t v = cli_u64(opt, s);
    if (v > UINT32_MAX) fatal("%s value is too large: '%s'", opt, s);
    return (uint32_t)v;
}

static double cli_double(const char *opt, const char *s) {
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (errno || end == s || *end != '\0' || !isfinite(v))
        fatal("%s expects a finite number, got '%s'", opt, s);
    return v;
}

static bool same_existing_file(const char *a, const char *b) {
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 &&
           sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

static void output_parent_dir(const char *path, char out[PATH_MAX]) {
    const char *slash = strrchr(path, '/');
    if (!slash) snprintf(out, PATH_MAX, ".");
    else if (slash == path) snprintf(out, PATH_MAX, "/");
    else {
        size_t n = (size_t)(slash - path);
        if (n >= PATH_MAX) fatal("output directory path is too long");
        memcpy(out, path, n);
        out[n] = '\0';
    }
}

static Rh *ctx_new(void) {
    Rh *c = calloc(1, sizeof(Rh));
    if (!c) fatal("out of memory (search context)");
    omp_init_lock(&c->sh_own.lock);
    c->sh = &c->sh_own;
    return c;
}

int main(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        fputs(k_usage, stdout);
        return 0;
    }
    if (argc < 4) { fputs(k_usage, stderr); return 1; }
    const char *seed_path = argv[1];
    const char *csv_path  = argv[2];
    g_out_path = argv[3];
    if (!g_out_path[0] || g_out_path[0] == '-')
        fatal("the third positional argument must be output.csv");
    int nthreads = 0;
    const char *strip_only = NULL;   /* a strip-search flag, refused with --columns/--reflow */
    const char *tie_flag = NULL;     /* --ties/--tie_depth: refused with --columns only */

    for (int i = 4; i < argc; i++) {
        const char *a = argv[i];
        reject_removed_flag(a);
        if (strip_only_flag(a)) {
            if (!strcmp(a, "--ties") || !strcmp(a, "--tie_depth")) tie_flag = a; else strip_only = a;
        }
        int ci = corner_index(a);
        if (ci >= 0 && i+1 < argc) g_pin_corner[ci] = cli_int(a, argv[++i]);
        else if (!strcmp(a, "--start_row") && i+1 < argc) o_line_first = cli_u32(a, argv[++i]);
        else if (!strcmp(a, "--num_rows") && i+1 < argc) o_line_count = cli_u32(a, argv[++i]);
        else if (!strcmp(a, "--strip_width") && i+1 < argc) { o_W = cli_int(a, argv[++i]); o_W_set = true; }
        else if (!strcmp(a, "--rounds") && i+1 < argc) o_rounds = cli_int(a, argv[++i]);
        else if (!strcmp(a, "--rotate") && i+1 < argc) { o_rotate = cli_int(a, argv[++i]); o_rotate_set = true; }
        else if (!strcmp(a, "--cw")) o_reverse = true;
        else if (!strcmp(a, "--ccw")) o_reverse = false;
        else if (!strcmp(a, "--stop_row") && i+1 < argc) g_stop_level = cli_int(a, argv[++i]);
        else if (!strcmp(a, "--hold_band")) o_hold_band = true;
        else if (!strcmp(a, "--keep_base")) o_keep_base = true;
        else if (!strcmp(a, "--one_end")) o_one_end = true;
        else if (!strcmp(a, "--no_edge")) o_no_edge = 1;
        else if (!strcmp(a, "--trim")) {
            o_trim = TRIM_AUTO;
            if (i+1 < argc && isdigit((unsigned char)argv[i+1][0])) o_trim = cli_u32(a, argv[++i]);
        }
        else if (!strcmp(a, "--emit_any")) o_emit_any = true;
        else if (!strcmp(a, "--columns")) {
            o_columns = true;
            const char *v = i+1 < argc ? argv[i+1] : "";
            if (v[0] && strspn(v, "0123456789,") == strlen(v)) { i++; parse_columns_list(v); }
        }
        else if (!strcmp(a, "--reflow")) {
            o_reflow = true;
            const char *v = i+1 < argc ? argv[i+1] : "";
            if (v[0] && strspn(v, "0123456789,") == strlen(v)) { i++; parse_columns_list(v); }
        }
        else if (!strcmp(a, "--passes") && i+1 < argc) o_passes = cli_int(a, argv[++i]);
        else if (!strcmp(a, "--breaks") && i+1 < argc) g_max_breaks = cli_int(a, argv[++i]);
        else if (!strcmp(a, "--clue_center")) g_clue_mask |= CLUE_CENTER;
        else if (!strcmp(a, "--clue_corners")) g_clue_mask |= CLUE_CORNERS;
        else if (!strcmp(a, "--ties") && i+1 < argc) { g_ties = cli_u32(a, argv[++i]); o_ties_set = true; }
        else if (!strcmp(a, "--tie_depth") && i+1 < argc) { g_tie_depth = cli_u32(a, argv[++i]); o_tie_depth_set = true; }
        else if (!strcmp(a, "--time_limit") && i+1 < argc) { g_config_time_sec = cli_double(a, argv[++i]); o_time_set = true; }
        else if (!strcmp(a, "--wall_time") && i+1 < argc) g_max_wall_sec = cli_double(a, argv[++i]);
        else if (!strcmp(a, "--max_emitted") && i+1 < argc) g_max_boards = cli_u64(a, argv[++i]);
        else if (!strcmp(a, "--threads") && i+1 < argc) nthreads = cli_int(a, argv[++i]);
        else if (!strcmp(a, "--print_cmd")) g_print_cmd = true;
        else if (!strcmp(a, "--verbose")) g_verbose = true;
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) { fputs(k_usage, stdout); return 0; }
        else fatal("unknown or incomplete option %s (try --help)", a);
    }

    if (o_columns && o_reflow) fatal("--columns and --reflow are separate modes; give one");
    if (o_columns || o_reflow) {
        const char *mode = o_reflow ? "--reflow" : "--columns";
        if (strip_only || (o_columns && tie_flag))
            fatal("%s is a strip-search option; %s does not take it", strip_only ? strip_only : tie_flag, mode);
        if (o_reflow && g_max_breaks) fatal("--reflow re-tiles break-free; it does not take --breaks");
        if (!o_W_set) o_W = 3;
        if (!o_rotate_set) o_rotate = 0;
        if (!o_time_set) g_config_time_sec = o_reflow ? 0.0 : 10.0;
        if (o_W < 1 || o_W > CX_MAX_W) fatal("--strip_width must be 1..%d with %s", CX_MAX_W, mode);
        if (g_max_breaks > PUZZLE_SIDE) fatal("--breaks must be 0..%d with --columns", PUZZLE_SIDE);
        for (int k = 0; k < o_ncols; k++)
            if (o_cols[k] > PUZZLE_SIDE - o_W)
                fatal("%s: window %d is out of 0..%d for --strip_width %d",
                      mode, o_cols[k], PUZZLE_SIDE - o_W, o_W);
    }
    if (o_rounds < 1 || o_rounds > MAX_ROUNDS) fatal("--rounds must be 1..%d", MAX_ROUNDS);
    if (!o_columns && !o_reflow && o_W && (o_W < 2 || o_W > MAX_W)) fatal("--strip_width must be 0 or 2..%d", MAX_W);
    if (o_rotate < -3 || o_rotate > 3) fatal("--rotate must be -3..3");
    o_rotate = (o_rotate + 4) & 3;
    if (o_passes < 1 || o_passes > MAX_PASSES) fatal("--passes must be 1..%d", MAX_PASSES);
    if (g_ties < 1) fatal("--ties must be >= 1");
    if (g_stop_level < -1 || g_stop_level > 15) fatal("--stop_row must be 0..15");
    if (o_hold_band && g_stop_level >= 0)
        fatal("--hold_band already fixes the final-side endpoint; remove --stop_row");
    if (o_rounds == 4 && o_hold_band)
        fatal("--hold_band is for --rounds 1..3: with 4 rounds only the core is kept, and holding "
              "part of the final side would fix where round 1 starts again");
    if (o_keep_base && o_rounds != 4) fatal("--keep_base needs --rounds 4");
    if (o_trim && o_rounds != 4) fatal("--trim needs --rounds 4");
    if (o_no_edge) {
        if (o_keep_base) fatal("--keep_base keeps edge pieces; --no_edge has none");
        for (int k = 0; k < 4; k++)
            if (g_pin_corner[k] >= 0) fatal("--%s pins a corner piece; --no_edge has none", k_corner_name[k]);
        if (g_stop_level == 0) fatal("--stop_row 0 is an edge row; with --no_edge the sides run over rows 1..14");
        o_emit_any = true;      /* a complete board with breaks outscores its break-free result */
    }
    if (o_trim == TRIM_AUTO) {
        if (!o_time_set) g_config_time_sec = TRIM_SEC;
        if (g_config_time_sec <= 0.0 && g_max_wall_sec <= 0.0)
            fatal("a bare --trim samples until the time is over: give --time_limit, --wall_time or --trim N");
    }
    if (o_rounds == 4 && o_passes > 1)
        fatal("--passes is for --rounds 1..3 (later passes hold the final side's far half); "
              "with --rounds 4 run one pass");
    if (o_passes > 1 && g_stop_level >= 0)
        fatal("--passes holds the final side's far half in later passes, which already fixes "
              "its endpoint; remove --stop_row");
    if (g_max_breaks < 0) fatal("--breaks must be >= 0");
    if (g_config_time_sec < 0.0 || g_max_wall_sec < 0.0) fatal("time limits must be non-negative");
    if (nthreads < 0) fatal("--threads must be >= 0");
    g_tie_pool = g_ties > 256 ? 4 * g_ties : 1024;
    if (o_reflow) {
        if (!o_ties_set) g_ties = 0;                    /* every variant */
        if (!o_tie_depth_set) g_tie_depth = 0;          /* any change counts */
    }

    omp_set_dynamic(0);
    omp_set_max_active_levels(1);
    if (nthreads > 0) { omp_set_num_threads(nthreads); g_nthreads = nthreads; }
    else g_nthreads = omp_get_max_threads();
    signal(SIGINT, handle_stop);
    signal(SIGTERM, handle_stop);

    if (same_existing_file(g_out_path, csv_path) || !strcmp(g_out_path, csv_path))
        fatal("output file must differ from the input boards file");
    if (same_existing_file(g_out_path, seed_path) || !strcmp(g_out_path, seed_path))
        fatal("output file must differ from the seed file");
    output_parent_dir(g_out_path, g_out_dir);
    int mn = snprintf(g_manifest_path, sizeof g_manifest_path, "%s%soutputs.txt",
                      g_out_dir, !strcmp(g_out_dir, "/") ? "" : "/");
    if (mn < 0 || (size_t)mn >= sizeof g_manifest_path) fatal("manifest path is too long");
    if (!strcmp(g_out_path, g_manifest_path) || same_existing_file(g_out_path, g_manifest_path))
        fatal("output file cannot be the manifest %s", g_manifest_path);

    g_t_start = omp_get_wtime();
    g_next_progress = g_t_start + 60.0;
    uint32_t data_rows = 0;
    read_jobs(csv_path, &data_rows);

    printf("\n=== E555 roundhouse ===\n\n");
    print_time_stamp("started", -1.0);
    if (g_print_cmd) print_cmd(argv[0], seed_path, csv_path, g_out_path);
    char sp[96]; spiral_text(o_reverse, o_rotate, o_rounds, false, sp, sizeof sp);
    char rtxt[16]; snprintf(rtxt, sizeof rtxt, "%d", o_rotate == 3 ? -1 : o_rotate);
    if (o_trim && !o_rotate_set) {
        snprintf(sp, sizeof sp, "%s, ending on each board's emptiest side", o_reverse ? "CW" : "CCW");
        snprintf(rtxt, sizeof rtxt, "auto");
    }
    char wtxt[16];
    if (o_W) snprintf(wtxt, sizeof wtxt, "%d", o_W); else snprintf(wtxt, sizeof wtxt, "auto");
    printf("[cfg] seed_file=%s output=%s\n", seed_path, g_out_path);
    if (g_nlines)
        printf("[cfg] boards=%s: %u data rows, using rows %u..%u (%u board%s)\n", csv_path, data_rows,
               g_lines[0].line, g_lines[g_nlines-1].line, g_nlines, g_nlines == 1 ? "" : "s");
    else
        printf("[cfg] boards=%s: %u data rows, none selected by --start_row %u\n", csv_path,
               data_rows, o_line_first);
    if (o_columns) print_columns_cfg();
    else if (o_reflow) print_reflow_cfg();
    else {
        printf("[cfg] pass 1: %s; rounds=%d rotate=%s W=%s hold=%s stop_row=", sp, o_rounds,
               rtxt, wtxt, o_hold_band ? "on" : "off");
        if (g_stop_level >= 0) printf("%d\n", g_stop_level); else printf("none (deepest reach)\n");
        if (o_no_edge)
            printf("[cfg] no_edge: the 60 edge and corner pieces are taken off and stay off; a side of W is "
                   "W-1 inner layers over rows 1..14; pieces= counts inner pieces, %d = all\n", EXPECTED_INNER);
        if (o_rounds == 4)
            printf("[cfg] 4 rounds: only the centred core is kept%s; round 1 starts from every record "
                   "beside its corner%s%s\n",
                   o_keep_base ? " (and round 1's base where the board has it)" : "",
                   o_keep_base ? " (or on the base)" : "",
                   o_no_edge ? "" : ", rounds 1 and 2 end only where the next round can turn its corner");
        if (!o_one_end && !o_hold_band && g_stop_level < 0)
            printf("[cfg] final side: grown from its start and, from every node, back from its closing "
                   "%s%s; the pieces of both ends count\n", o_no_edge ? "row" : "corner",
                   o_keep_base ? " (round 4 lifts the base block and searches it again)" : "");
        if (o_trim == TRIM_AUTO)
            printf("[cfg] trim: beams through rounds 1..3, the first with the board's own sides (width %d), "
                   "then others with a little noise (width %d), and round 4 exact from each set of sides "
                   "they complete, until the time limit or %d beams in a row complete no new sides\n",
                   TRIM_QUICK, TRIM_WIDTH, TRIM_DRY);
        else if (o_trim)
            printf("[cfg] trim=%u: rounds 1..3 are one beam of the %u best boards per level by their "
                   "colours, and the board's own sides; round 4 is exact from each set of sides it "
                   "completes\n", o_trim, o_trim);
        if (o_passes > 1)
            printf("[cfg] passes=%d: each later pass searches again from every tie of the pass before "
                   "(up to ties^passes boards per input), reverses the spiral and ends on %s again "
                   "(the same rounds with --hold_band); a branch stops after 2 passes without a gain\n",
                   o_passes, side_text(o_reverse, o_rotate, o_rounds));
        printf("[cfg] ties=%u per search, the most different of up to %u sampled; tie_depth=%u breaks=%d time_limit=",
               g_ties, g_tie_pool, g_tie_depth, g_max_breaks);
        if (g_config_time_sec > 0) printf("%gs per search", g_config_time_sec); else printf("none");
        printf(" wall_time=");
        if (g_max_wall_sec > 0) printf("%gs", g_max_wall_sec); else printf("none");
        printf(" max_emitted=");
        if (g_max_boards) printf("%" PRIu64 "\n", g_max_boards); else printf("none\n");
        printf("[cfg] threads=%d (one board per thread", g_nthreads);
        if (o_rounds > 1) printf("; with fewer than %d searches, each is split over all threads", g_nthreads);
        printf(")");
        if (g_clue_mask) printf(" clues=%s%s", g_clue_mask & CLUE_CENTER ? "center" : "",
                                (g_clue_mask & CLUE_CORNERS) ? (g_clue_mask & CLUE_CENTER ? "+corners" : "corners") : "");
        for (int k = 0; k < 4; k++) if (g_pin_corner[k] >= 0) printf(" %s=%d", k_corner_name[k], g_pin_corner[k]);
        printf("\n\n");
    }
    fflush(stdout);

    g_free_edges = true;
    lf_init();
    zob_init();
    load_seed_and_catalog(seed_path);
    seed_save();
    build_inner_color_totals();
    if (g_clue_mask) check_frame_maps();
    for (int k = 0; k < 4; k++)
        if (g_pin_corner[k] >= 0 &&
            (g_pin_corner[k] >= NUM_PIECES || rh_zero_count(g_pin_corner[k]) != 2))
            fatal("--%s %d is not a corner piece", k_corner_name[k], g_pin_corner[k]);
    for (uint32_t i = 0; i < g_nlines; i++) {
        for (int p = 0; p < NUM_PIECES && o_no_edge; p++)
            if (rh_zero_count(p)) { g_lines[i].input.pos[p] = 999; g_lines[i].input.rot[p] = 0; }
        score_user(&g_lines[i].input);
        Job *j = job_new();
        j->li = i; j->pass = 1; j->cur = g_lines[i].input; j->fam = UINT32_MAX;
    }

    g_ctx = xmalloc((size_t)g_nthreads * sizeof(Rh *));
    g_wctx = xmalloc((size_t)g_nthreads * sizeof(Rh *));
    g_dbs = calloc((size_t)g_nthreads, sizeof(RhDb));
    g_bases = calloc((size_t)g_nthreads, sizeof(RhDb));
    if (!g_dbs || !g_bases) fatal("out of memory");
    for (int t = 0; t < g_nthreads; t++) {
        g_ctx[t] = ctx_new(); g_ctx[t]->db = g_ctx[t]->own_db = &g_dbs[t]; g_ctx[t]->base = &g_bases[t];
        g_wctx[t] = ctx_new();
    }

    g_out_fp = fopen(g_out_path, "w");
    if (!g_out_fp) fatal("cannot create output file %s: %s", g_out_path, strerror(errno));
    manifest_add(g_out_path);

    if (o_columns) run_columns();
    else if (o_reflow) run_reflow();
    else {
        for (int pass = 1; pass <= o_passes; pass++) run_pass(pass);
        finish_run();
    }
    if (g_stop) printf("[stop] interrupted: the boards found so far were written\n");
    else if (g_max_wall_sec > 0.0 && omp_get_wtime() - g_t_start >= g_max_wall_sec)
        printf("[stop] --wall_time reached: the boards found so far were written\n");

    if (fclose(g_out_fp) != 0) fatal("cannot close output file %s: %s", g_out_path, strerror(errno));
    g_out_fp = NULL;
    if (o_columns) print_columns_summary(omp_get_wtime() - g_t_start);
    else if (o_reflow) print_reflow_summary(omp_get_wtime() - g_t_start);
    else print_summary(omp_get_wtime() - g_t_start);
    manifest_write(g_out_dir);
    return 0;
}
