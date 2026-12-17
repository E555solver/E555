/*
 * E555_database.h -- E555 5-5-5 single-database module: public interface.
 *
 * This module owns everything that is NOT specific to the beam search: the
 * seed/catalog, the oriented-piece tables, the edge/border pools, the border
 * (bottom-row and left-column) enumerations, and -- the heart of the design --
 * a SINGLE 5-piece chain database, DB_5pieces, reused for all three horizontal
 * segments of every inner row.
 *
 * THE 5-5-5 DECOMPOSITION
 *   Every inner row is split into a fixed left-edge column and three 5-cell
 *   segments:
 *       col 0        cols 1-5        cols 6-10       cols 11-15
 *     [left edge]  [seg A: 5 in]  [seg B: 5 in]  [seg C: 4 in + right edge]
 *   The left-edge column (col 0) is fixed by the border configuration; the
 *   right edge (col 15) emerges automatically from the database (see below).
 *
 * THE SINGLE DATABASE
 *   DB_5pieces[left_color][b1][b2][b3][b4][b5] is a 6-D direct-index pointer
 *   array of packed chain records (a NULL cell = no legal chain for that
 *   key). The key is the inner color exposed to the LEFT of the chain's first
 *   piece, plus the five colors the chain exposes toward the BOTTOM. A record is
 *   either five inner pieces (when b5 is an inner color) OR four inner pieces and
 *   a final frame-right edge piece (when b5 is an edge-interface color). The two
 *   families never share a cell because inner colors (6..22) and edge-interface
 *   colors (1..5) are disjoint, so the lookup site always knows which decode to
 *   use from b5 alone.
 *
 *   The same array serves all three segments by feeding the left-neighbour's
 *   exposed right color as the key's left_color:
 *     seg A: left_color = (col-0 left-edge piece).right,  b = bottoms[1..5]
 *     seg B: left_color = (seg A last piece).right,        b = bottoms[6..10]
 *     seg C: left_color = (seg B last piece).right,        b = bottoms[11..15]
 *   In seg C, b5 = bottoms[15] is an edge-interface color (seeded by the
 *   bottom-right corner's top and perpetuated by each right edge's exposed top),
 *   so that cell holds only 4-inner+edge chains -- the right edge appears for
 *   free, with no separate right database.
 *
 * BUILD COST AND THE DISK CACHE
 *   Inner cells (b5 inner) are border-row-independent and built ONCE (the
 *   dominant arena, several GB). Because they depend only on the seed file,
 *   they can be cached on disk with --db_file: the first run builds, sorts and
 *   writes the arena; later runs mmap it back in seconds (db_cache_load /
 *   db_cache_save). Edge cells (b5 edge-interface) depend on which edges may
 *   terminate a chain, decided by --free_edges: free mode admits all 56
 *   non-corner edges (border-independent -> built once per run), fixed mode
 *   admits only the border row's pre-rotated right edges (built per border row,
 *   tiny). A bottom/left ORDERING change never rebuilds anything.
 *
 * THE FAN-OUT TABLE
 *   g_fanout[b1][b2][b3][b4][b5raw] caches, for every 5-color bottom signature,
 *   the total number of DB records summed over all 17 possible left neighbours.
 *   It is the left-agnostic "how continuable are these five exposed tops"
 *   measure used by the in-cell promise sort, the border ranking, and the beam's
 *   one-row lookahead -- replacing 17 scattered pointer dereferences per query
 *   with one lookup into a 15 MB table.
 *
 * See E555_beamer.c for the Stage B search architecture.
 */

#ifndef E555_DATABASE_V1_H
#define E555_DATABASE_V1_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

/* -- Constants ----------------------------------------------------------- */

#define PUZZLE_SIDE         16
#define NUM_PIECES          256
#define EDGE_LEN            14                       /* inner cells per row / side */
#define EXPECTED_INNER      196
#define CATALOG_SIZE        (EXPECTED_INNER * 4)     /* 784 oriented inner pieces */
#define NUM_COLORS_TOTAL    23
#define COLOR_MIN           6
#define COLOR_MAX           22
#define MAX_EDGE_SIDE_COLOR 5
#define NUM_EDGE_COLORS     (MAX_EDGE_SIDE_COLOR + 1)
#define NUM_INNER_COLORS    (COLOR_MAX - COLOR_MIN + 1)   /* 17 */
#define DIM_INNER           NUM_INNER_COLORS              /* 17 */
#define DIM_EDGE            NUM_EDGE_COLORS               /* 6  */

#define CHAIN_LEN           5     /* pieces in one DB chain / one row segment */
#define NUM_SEG             3     /* segments per inner row (A, B, C) */
#define DIM_B5              NUM_COLORS_TOTAL  /* 5th bottom: inner OR edge-iface, raw color */

/* Record format: each chain field is an index into the tiny (left_color,
 * bottom_color) bucket of the catalog (max ~7 pieces), so a field is g_lb_bits
 * (~3) wide. Record widths are chosen at build time from the actual bucket
 * sizes; see g_lb_bits / g_term_bits / g_rec_bytes_inner / g_rec_bytes_edge. */
#define MAX_LB_BUCKET       64    /* cap on a single (left,bottom) bucket (assert) */
#define MAX_EDGE_TERMINALS  56    /* non-corner edge pieces (free mode upper bound) */

/* Stop-row ceiling. DB_5pieces is NOT dead-end pruned (a 5-chain's tops do not
   determine the next cell -- that needs the next row's left-neighbour color), so
   there is no row-14 under-representation: rows 1..14 are all buildable. Rows
   14-15 belong to Stage C by design, so we keep stop_row <= 13. */
#define MAX_DRILL_DEPTH     (EDGE_LEN - 1)   /* 13 */

#define INNER_IDX(c)        ((c) - COLOR_MIN)

#define NCELL_DB ((uint64_t)DIM_INNER*DIM_INNER*DIM_INNER*DIM_INNER*DIM_INNER*DIM_B5)

/* Fan-out table: one slot per (b1,b2,b3,b4) inner-color suffix x b5 raw color.
   Also the per-left_color stride of the flat DB index (la is the outermost key
   dimension), which build_fanout exploits. */
#define FANOUT_N ((uint64_t)DIM_INNER*DIM_INNER*DIM_INNER*DIM_INNER*DIM_B5)

/* -- Core typedefs -------------------------------------------------------- */

typedef struct {
    uint16_t piece_id;
    uint8_t  rotation;
    uint8_t  top, right, bottom, left;
} Oriented;

/* -- Eternity II clue pieces ------------------------------------------------ */
/* One published hint: a piece pinned to a cell in a fixed orientation. Rows are
   this repo's bottom-up rows, spins are CCW, piece ids are 0-based -- the
   published data is 1-based and top-down, converted once (our_id = classic-1).

   Orientation o is the hypothesis that our row 0 is the puzzle side reached by
   rotating the published board o quarter-turns clockwise. Our border is chosen
   by our own search, so which physical side is "the bottom" is free, and a
   solution rotated 90 degrees satisfies the edge rules but NOT the clues -- so
   completeness needs all four. Index 0 is the center clue; 1..2 are the two
   corner clues a bottom-up beam can reach; 3..4 sit on row 13 and are only ever
   RESERVED, never pinned, so the supply accounting stays exact. --stop_row 13
   IS legal (MAX_DRILL_DEPTH is 13): searching row 13 simply builds it from other
   pieces and leaves those two clues off the board, which is the deliberate
   choice -- there is no point spending the hardest rows in the search on two
   optional pieces this close to the top. */
typedef struct { uint8_t row, col; uint16_t piece; uint8_t spin; } ClueCell;

#define CLUE_N            5      /* entries per orientation                   */
#define CLUE_N_REACHABLE  3      /* entries 0..2 are placed; 3..4 are reserved */
#define CLUE_CENTER   0x1u       /* --clue_center  : entry 0                  */
#define CLUE_CORNERS  0x2u       /* --clue_corners : entries 1..2 (+3..4 held) */

/* One DB cell: a flat array of n packed chain records. Record stride is
 * g_rec_bytes_inner for inner cells, g_rec_bytes_edge for edge cells (set at
 * build time). */
typedef struct {
    uint32_t n;
    uint32_t _pad;
    uint8_t  rec[];
} Cell;

/* Byte stride from one Cell to the next in an arena: the header plus n packed
 * records, rounded up so every Cell keeps its own 4-byte alignment. The records
 * themselves are read and written by rec_load/rec_store, which go through
 * memcpy and do not care where they land -- but `n` is a uint32_t, so without
 * this round-up a cell holding an odd number of 2-byte records (which is what
 * both shipped seeds produce: g_lb_bits=3 -> g_rec_bytes_inner=2) leaves the
 * NEXT cell at 2 mod 4, and reading its `n` is a misaligned load.
 *
 * Every arena size calculation, construction loop, cache write and cache load
 * has to use this one function: they all encode the same layout, and an offset
 * computed one way against an arena laid out the other way points into the
 * middle of a record. */
static inline uint64_t cell_stride(uint32_t n, int rec_bytes) {
    uint64_t b = sizeof(Cell) + (uint64_t)n * (uint64_t)rec_bytes;
    return (b + _Alignof(Cell) - 1) / _Alignof(Cell) * _Alignof(Cell);
}

typedef struct { uint64_t s[2]; } RNG;

/* One enumerated bottom-row ordering (p[0]=cBL .. p[15]=cBR). rtop0[c] is that
   row's exposed top color at column c; used[] covers the 14 bottom edges plus
   cBL and cBR; rank is the row-1 fan-out used to pick the most productive ones. */
typedef struct {
    const Oriented *p[PUZZLE_SIDE];
    int             rtop0[PUZZLE_SIDE];
    uint64_t        used[4];
    double          rank;
} BottomOrder;

/* One enumerated left-column ordering (p[0]=cBL .. p[15]=cTL). right[r] is the
   inner color the col-0 piece at row r exposes to its right (= seg A left_color
   for that row); used[] covers the 14 left edges plus cBL and cTL. */
typedef struct {
    const Oriented *p[PUZZLE_SIDE];
    int             right[PUZZLE_SIDE];
    uint64_t        used[4];
    double          rank;
} LeftOrder;

/* -- Shared globals (defined in E555_database.c) ----------------------- */

extern int g_seed_top[NUM_PIECES];
extern int g_seed_right[NUM_PIECES];
extern int g_seed_bottom[NUM_PIECES];
extern int g_seed_left[NUM_PIECES];

extern int g_inner_ids[EXPECTED_INNER];
extern int g_num_inner;

extern uint64_t g_seed_file_hash;   /* fnv1a of the seed file bytes (db cache key) */

extern Oriented g_cat[CATALOG_SIZE];
extern int      g_cat_count;

/* Oriented inner pieces bucketed by their LEFT color; g_cat_to_local maps a
   catalog index to its position inside its own left bucket. */
extern int g_left_bucket[NUM_COLORS_TOTAL][CATALOG_SIZE];
extern int g_left_count[NUM_COLORS_TOTAL];
extern int g_cat_to_local[CATALOG_SIZE];

/* Oriented inner pieces bucketed by their (LEFT, BOTTOM) colors. A chain
   record stores, per piece, the piece's index WITHIN this tiny bucket (both the
   left color, from chaining, and the bottom color, from the cell key, are known
   at decode time). g_cat_to_lb_local maps a catalog index to that position. */
extern int g_lb_bucket[NUM_COLORS_TOTAL][NUM_COLORS_TOTAL][MAX_LB_BUCKET];
extern int g_lb_count[NUM_COLORS_TOTAL][NUM_COLORS_TOTAL];
extern int g_cat_to_lb_local[CATALOG_SIZE];

/* The same buckets, flattened for the chain walk. Walking a chain asked three
   questions per piece -- is this index inside the bucket (g_lb_count), which
   catalog entry is it (g_lb_bucket), what are that piece's id and right color
   (g_cat) -- and answered them with three dependent loads. Every answer is
   fixed once the catalog is built, so they are packed into one word per
   (left, bottom, index): the walk becomes a single load.

   A slot past the end of its bucket carries DEAD, so "index out of range" is
   the same test as "piece already used" and the bounds check disappears too.
   Records decoded against a cell key they were not built for is exactly how
   that arises, which is why the case is kept rather than assumed away.
   23 x 23 x 64 x 4 B = 135 KB, built once by build_catalog_indices(). */
#define LBSTEP_DEAD     0x80000000u
#define LBSTEP_CI(s)    ((int)((s) & 0x3FFu))          /* catalog index, < 1024 */
#define LBSTEP_RIGHT(s) ((int)(((s) >> 10) & 0x1Fu))   /* right color, < 32     */
#define LBSTEP_PID(s)   ((uint16_t)(((s) >> 15) & 0x1FFu))  /* piece id, < 512  */
extern uint32_t g_lb_step[NUM_COLORS_TOTAL][NUM_COLORS_TOTAL][MAX_LB_BUCKET];

/* Enumerate conflict-free chains of `len` oriented inner pieces: left neighbour
   exposes `la`, piece i presents bottoms[i] downward, and when pin_idx >= 0 the
   catalog entry pin_ci sits at that position. A pinned CLUE piece is barred from
   the database (g_db_exclude), so no stored chain can supply it -- this walk is
   the only way a clue row's segment gets built. pin_ci is exempt from `forbid`
   (clue pieces are reserved in the board's used set from the start), everything
   else is tested against it. Writes up to max_out chains; returns how many.
   pin_idx < 0 enumerates unpinned, which reproduces the database cell for the
   same key and is what the self-check compares against.

   A TOPCOLOR pin constrains what the cell shows the row ABOVE. It is how the
   row below a clue is generated: a clue's bottom face must meet the piece
   under it, and filtering finished children instead is not equivalent in
   effect -- the beam keeps about one child per A record, so rejecting 98.6%
   of them starves the row rather than reshaping it. */
#define PIN_PIECE     0   /* pin_val = catalog index of the oriented piece   */
#define PIN_TOPCOLOR  1   /* pin_val = the color that cell must expose UPWARD */
int enumerate_pinned_segment(int la, const uint8_t bottoms[], int len,
                             int pin_idx, int pin_kind, uint16_t pin_val,
                             const uint64_t forbid[4],
                             uint16_t (*out)[CHAIN_LEN], int max_out);

/* Record field widths and byte sizes, chosen at build time from the bucket sizes.
   g_lb_bits: bits per inner-piece field. g_term_bits: bits for the edge-terminal
   field (index within its per-left terminal bucket). Inner record = 5*g_lb_bits
   bits; edge record = 4*g_lb_bits + g_term_bits bits. Both asserted <= 32. */
extern int g_lb_bits, g_term_bits;
extern int g_rec_bytes_inner, g_rec_bytes_edge;

extern uint8_t  g_spin[NUM_PIECES];
extern Oriented g_bottom_pool[EDGE_LEN];
extern int      g_bottom_count;
extern Oriented g_left_pool[EDGE_LEN];
extern int      g_left_count_pool;

extern Oriented g_cBL, g_cBR, g_cTL, g_cTR;
extern bool     g_has_cBL, g_has_cBR, g_has_cTL, g_has_cTR;

/* Optional user-pinned corners for --random_edges (indexed by role 0=BL 1=BR
   2=TL 3=TR); a seed piece index 0..255, or -1 for a free (randomly sampled)
   role. Set by the beamer CLI, resolved/validated by finalize_fixed_corners. */
extern int      g_fixed_corner_pid[4];

/* --exhaust_border_color (beamer): when g_exhaust_colour is a frame colour
   1..5, the random samplers below only publish borders that use it up within
   the bottom row and left rows 1..g_exhaust_rows (the stop row): every edge
   piece carrying it lies there, and neither top corner nor BR's top carries
   it. Pieces carrying it are drawn EXHAUST_WEIGHT times as often. 0 = off. */
extern int      g_exhaust_colour;
extern int      g_exhaust_rows;

/* Whether colour c can be used up at all under the pinned corners: some corner
   assignment keeps it off both top corners and BR's top, and its edges fit in
   the bottom row plus `rows` left cells. Deterministic: no sampling. */
bool exhaust_colour_possible(int c, int rows);

/* Edge-terminal pool: every edge piece that may END a chain, oriented
   frame-right (frame on the right, exposing an edge-interface top/bottom and an
   inner left). Free mode: all non-corner edges. Fixed mode: the border row's
   right edges only. Bucketed by the inner LEFT color it must match. */
extern Oriented g_edge_term[MAX_EDGE_TERMINALS];
extern int      g_edge_term_count;
extern int      g_edge_term_by_left[NUM_COLORS_TOTAL][MAX_EDGE_TERMINALS];
extern int      g_edge_term_by_left_n[NUM_COLORS_TOTAL];

/* The one database. Inner cells (b5 inner) live in the permanent arena (or the
   mmapped --db_file); edge cells (b5 edge-interface) live in g_edge_arena
   (rebuilt per border row in fixed mode, once in free mode). */
extern Cell *g_db[DIM_INNER][DIM_INNER][DIM_INNER][DIM_INNER][DIM_INNER][DIM_B5];

extern uint32_t g_db_max_cell_n;     /* sizing for the fan-out sort buffer */

/* Left-agnostic fan-out: g_fanout[suffix] = sum over the 17 left colors of the
   record count of DB[la][suffix]. Built once for the inner b5 slots, refreshed
   for the edge b5 slots after every edge-cell (re)build. */
extern uint64_t *g_fanout;

extern BottomOrder *g_bottoms;  extern size_t g_bottom_n;
extern LeftOrder   *g_lefts;    extern size_t g_left_n;

/* Shared run flags, set by the solver's main() before the builds run. */
extern int  g_nthreads;
extern bool g_verbose;
extern bool g_print_cmd;
extern bool g_free_edges;

/* Pieces barred from the database: excluded pieces never enter a chain record
   or the edge-terminal pool (used e.g. to build a reduced database for a board
   whose lower rows are already fixed). All-zero (the default) = no exclusion. */
extern uint64_t g_db_exclude[4];

/* Clue state, set by the solver's main() before the database is built.
   g_clue_mask is a CLUE_* bitmask (0 = clues off, the default); g_clue_orients
   is a 4-bit set of enabled orientations. */
extern const ClueCell g_clue[4][CLUE_N];
extern uint32_t g_clue_mask;
extern uint8_t  g_clue_orients;

/* --pin_clue N: name the clue frame by the quadrant its CENTER clue sits in,
   rather than by an orientation index nobody can read off a board. N = 0 means
   unpinned and returns -1; 1..4 run anticlockwise from the lower left and
   return the matching index into g_clue. The full table, and why N-1 is NOT
   that index, is beside g_clue in E555_database.c. */
int         clue_orient_for_pin(int n);
int         clue_pin_for_orient(int o);   /* the inverse; 0 if o is not 0..3 */
const char *clue_pin_quadrant_name(int n);

extern int g_top_border_inner_count[NUM_COLORS_TOTAL];
extern int g_inner_color_total[NUM_COLORS_TOTAL];

/* Memory tracking for the two database arenas. */
extern uint8_t *g_inner_arena;  extern size_t g_inner_arena_size;
extern uint8_t *g_edge_arena;   extern size_t g_edge_arena_size;

/* Init timing, for the end-of-run summary (seconds). */
extern double g_time_db_build, g_time_db_sort;

/* -- Inline utilities ----------------------------------------------------- */

static inline uint64_t piece_bit(uint16_t pid) { return 1ULL << (pid & 63u); }
static inline bool used_test(const uint64_t used[4], uint16_t pid) {
    return (used[pid >> 6] & piece_bit(pid)) != 0;
}
static inline void used_set(uint64_t used[4], uint16_t pid) {
    used[pid >> 6] |= piece_bit(pid);
}
static inline void used_clear(uint64_t used[4], uint16_t pid) {
    used[pid >> 6] &= ~piece_bit(pid);
}

static inline bool color_is_inner(int c) { return c >= COLOR_MIN && c <= COLOR_MAX; }
static inline bool color_is_edge_iface(int c) { return c >= 1 && c <= MAX_EDGE_SIDE_COLOR; }

static inline bool masks_intersect4(const uint64_t a[4], const uint64_t b[4]) {
    return ((a[0] & b[0]) | (a[1] & b[1]) | (a[2] & b[2]) | (a[3] & b[3])) != 0;
}

/* Can an unused inner piece fill a cell whose left and bottom colours are both
   fixed (raw inner colours L, B)? The (left, bottom) bucket holds 2.7 oriented
   pieces on average (784 over 17 x 17 pairs, at most 7 on the real puzzle), so
   this is a few loads and bit tests. The beam lookahead asks it of the next
   row's column-1 cell, the one cell whose two colours are known before the row
   is chosen (PROJECT_E555.md 5.5). */
static inline bool lb_any_free(int L, int B, const uint64_t used[4]) {
    const int n = g_lb_count[L][B];
    for (int k = 0; k < n; k++)
        if (!used_test(used, LBSTEP_PID(g_lb_step[L][B][k]))) return true;
    return false;
}

/* Flat index into the 6-D pointer array. la,b1..b4 are INNER_IDX (0..16);
   b5 is a RAW color (0..22), so one index covers both inner and edge-iface.
   la is the outermost dimension: db_flat = la*FANOUT_N + fan_flat. */
static inline size_t fan_flat(int b1, int b2, int b3, int b4, int b5raw) {
    return ((((size_t)b1*DIM_INNER + b2)*DIM_INNER + b3)*DIM_INNER + b4)*DIM_B5 + b5raw;
}
static inline size_t db_flat(int la, int b1, int b2, int b3, int b4, int b5raw) {
    return (size_t)la*FANOUT_N + fan_flat(b1, b2, b3, b4, b5raw);
}

/* -- Record codec (variable byte width) ------------------------------------ */
/* A record is a little-endian bitstream of fixed-width fields packed into the low
   bits of a uint32 (the whole record is <= 32 bits, asserted at build time).
   Inner record: five g_lb_bits fields = the 5 inner pieces' (left,bottom)-bucket
   indices. Edge record: four g_lb_bits fields (the 4 inner pieces) + one
   g_term_bits field (the terminal's index within its per-left terminal bucket).
   The cell's b5 (inner vs edge-iface) tells the site which decode to use. */

/* Read/write the j-th record (exactly nbytes bytes -- never over-reads). */
static inline uint32_t rec_load(const uint8_t *base, size_t j, int nbytes) {
    uint32_t w = 0; memcpy(&w, base + j * (size_t)nbytes, (size_t)nbytes); return w;
}
static inline void rec_store(uint8_t *base, size_t j, int nbytes, uint32_t w) {
    memcpy(base + j * (size_t)nbytes, &w, (size_t)nbytes);
}

static inline uint32_t pack_inner(const uint8_t f[CHAIN_LEN], int bits) {
    uint32_t w = 0;
    for (int i = 0; i < CHAIN_LEN; i++) w |= (uint32_t)f[i] << (bits * i);
    return w;
}
static inline void unpack_inner(uint32_t w, uint8_t f[CHAIN_LEN], int bits) {
    uint32_t m = (bits >= 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    for (int i = 0; i < CHAIN_LEN; i++) f[i] = (uint8_t)((w >> (bits * i)) & m);
}
static inline uint32_t pack_edge(const uint8_t f4[CHAIN_LEN-1], int term_idx,
                                 int bits, int tbits) {
    uint32_t w = 0; (void)tbits;
    for (int i = 0; i < CHAIN_LEN-1; i++) w |= (uint32_t)f4[i] << (bits * i);
    w |= (uint32_t)term_idx << (bits * (CHAIN_LEN-1));
    return w;
}
static inline void unpack_edge(uint32_t w, uint8_t f4[CHAIN_LEN-1], int *term_idx,
                               int bits, int tbits) {
    uint32_t m  = (1u << bits)  - 1u;
    uint32_t tm = (1u << tbits) - 1u;
    for (int i = 0; i < CHAIN_LEN-1; i++) f4[i] = (uint8_t)((w >> (bits * i)) & m);
    *term_idx = (int)((w >> (bits * (CHAIN_LEN-1))) & tm);
}

/* Walk an inner chain of `count` pieces from `start_left` color, reading one
   g_lb_step word per piece. bottoms[i] is the RAW bottom color of piece i
   (= the cell key). Fills ci_out[] and OR-s the pieces into mask_inout[]. Returns
   false if a local index is out of range for its bucket (reliability): that slot
   carries LBSTEP_DEAD.

   loc[i] is a g_lb_bits-wide field and bits_for() never returns more bits than
   MAX_LB_BUCKET has slots, so the index is always inside the table -- asserted
   once at startup in build_catalog_indices() rather than tested here. */
static inline bool decode_inner_chain(const uint8_t loc[], int count, int start_left,
                                      const uint8_t bottoms[], uint16_t ci_out[],
                                      uint64_t mask_inout[4], const uint64_t forbid[4]) {
    int cl = start_left;
    for (int i = 0; i < count; i++) {
        int b = bottoms[i];
        if (cl < 0 || cl >= NUM_COLORS_TOTAL || b < 0 || b >= NUM_COLORS_TOTAL) return false;
        uint32_t s = g_lb_step[cl][b][loc[i]];
        if (s & LBSTEP_DEAD) return false;
        ci_out[i] = (uint16_t)LBSTEP_CI(s);
        cl = LBSTEP_RIGHT(s);
        uint16_t pid = LBSTEP_PID(s);
        uint64_t bit = piece_bit(pid);
        /* The caller's own disjointness test, applied per piece instead of once
           per finished chain. Cells hold ~142 records and deep rows have most
           pieces placed, so most chains die on a conflict; decoding the other
           four pieces first was the bulk of the expansion's work. Callers with
           nothing to forbid pass an all-zero mask, which never fires. */
        if (forbid[pid >> 6] & bit) return false;
        mask_inout[pid >> 6] |= bit;
    }
    return true;
}

/* -- Inline RNG (xoroshiro128++ + splitmix64) ----------------------------- */

static inline uint64_t rotl64(uint64_t x, int k) { return (x << k) | (x >> (64-k)); }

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

static inline RNG rng_for(uint64_t cfg_hash, uint32_t row,
                          uint32_t parent, uint32_t slice) {
    uint64_t h = splitmix64(cfg_hash
        ^ ((uint64_t)row    * 0x9E3779B97F4A7C15ULL)
        ^ ((uint64_t)parent * 0xBF58476D1CE4E5B9ULL)
        ^ ((uint64_t)slice  * 0x94D049BB133111EBULL));
    RNG r; r.s[0] = h; r.s[1] = splitmix64(h);
    return r;
}

/* Gumbel(0,1) = -log(-log U). The 53-bit draw is nudged off both endpoints so
   the double logarithm is always finite.

   Adding this to score/tau and taking the top K samples K DISTINCT items
   without replacement with probability proportional to exp(score/tau) (Kool,
   van Hoof & Welling 2019). tau -> 0 is greedy, tau -> inf is uniform. The
   beam selects its rows this way; the border ranking and the best-of-N side
   samplers use the same perturbation, which is why this lives here rather than
   in one of the three .c files that need it. NOTE the key is often NEGATIVE --
   any caller tracking a best-so-far needs a real "have one" flag, not a
   negative sentinel, since real ranks are sums of log1p and never go below 0. */
static inline double gumbel_noise(RNG *r) {
    double u = ((double)(rng_next(r) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
    return -log(-log(u));
}

/* The perturbed sort key, or the untouched rank when tau is 0 (selection off). */
static inline double gumbel_key(double rank, double tau, RNG *r) {
    return tau > 0.0 ? rank / tau + gumbel_noise(r) : rank;
}

/* -- Process utilities (defined in E555_database.c) -------------------- */

void  fatal(const char *fmt, ...);
void *xmalloc(size_t n);
void *xrealloc(void *ptr, size_t n);
void *arena_map(size_t bytes);
void  ensure_dir(const char *path);

/* Output manifest: register each path as it is opened, then write
 * <out_dir>/outputs.txt at exit listing the ones that actually grew, so a
 * script can read where the boards went instead of guessing the name or
 * globbing for it. An empty outputs.txt means "ran, emitted nothing". */
void  manifest_add(const char *path);
void  manifest_write(const char *dir);
uint64_t fnv1a_str(const char *s);
bool parse_u64_token(const char *s, unsigned long long *out);

/* -- Seed / catalog / pool setup ------------------------------------------ */

void load_seed_and_catalog(const char *path);   /* validates color structure */
void build_catalog_indices(void);
void build_inner_color_totals(void);
void classify_deal_from_rotations(void);
void build_edge_terminal_pool(void);     /* per border row; honours --free_edges */
void build_top_border_demands(void);
void validate_color_constants(void);

/* -- Database build / cache ------------------------------------------------ */

void build_db_inner(void);               /* inner cells (5 inner): once per seed */
void build_fanout_inner(void);           /* fan-out table, inner b5 slots */
void sort_db_by_fanout(void);            /* sort inner cells by promise (needs fan-out) */
void build_db_edge_and_sort(void);       /* edge cells + their fan-out slots + sort */

bool db_cache_load(const char *path);    /* mmap a cached inner DB; false = miss */
void db_cache_save(const char *path);    /* write the built+sorted inner DB */

/* -- Border enumeration / ranking ----------------------------------------- */

/* Records that can sit on 5 bottom colors, summed over all left neighbours
   (c0..c3 inner, c4raw inner-or-edge raw color). One fan-out table lookup. */
uint64_t db_seg_fanout(int c0, int c1, int c2, int c3, int c4raw);

/* The same, with the left neighbour known: the one cell db_seg_fanout sums over
   17 of. Zero means no chain of inner pieces fits there at all. */
uint64_t db_seg_count(int la, int c0, int c1, int c2, int c3, int c4raw);

/* log1p of the number of 5-piece VERTICAL strips of inner pieces that can stand
   in col 1 against rows r..r+4 of a left column. A quarter-turn CCW makes the
   column a bottom row -- phi(v).bottom = v.left, phi(v).top = v.right -- so the
   strip is an ordinary chain and db_seg_fanout counts it, marginalised over the
   unknown colour above. right[] is indexed by board row, so the arguments run
   DOWNWARD; read the other way a real board's own column counts zero. That
   ordering is the entire content of this function, so left_rank_of and the
   E555_COL_VERIFY self-check share it rather than each spelling it out.

   The finalizer deliberately does NOT use this. Its column is half locked --
   col 1 at rows 1..finalize_from is already occupied, and the reduced database
   has had those very pieces removed -- so a window reaching below the lock line
   counts strips for cells nothing will fill, against a database skewed against
   them; and restricting to windows above the line leaves none at all once fewer
   than CHAIN_LEN rows are free, which is the common case. Its own piece pools
   also vary from sample to sample, so its la_total measure is merely
   order-blind rather than constant, and it measured better: swapping it for
   this cost the clue_orient regression its emissions outright. */
double left_window_logfanout(const int right[PUZZLE_SIDE], int r);

void enumerate_bottoms(void);            /* fills g_bottoms / g_bottom_n */
void enumerate_lefts(void);              /* fills g_lefts / g_left_n */
/* Both need the DB; both set .rank and sort descending, so the caller's
   "take the first --top_bottoms/--top_columns" is the selection. tau = 0 stores
   the plain fan-out rank (greedy head, the default); tau > 0 stores the
   Gumbel-perturbed key instead, turning that same prefix into a sample without
   replacement. rng is unused at tau = 0.

   rank_lefts takes the bottom because a column's rank is conditional on it (see
   left_rank_of), so it belongs INSIDE the caller's bottom loop, once per bottom,
   not once per border row. It returns how many columns can complete row 1 at
   all; the rest sort last and are worth skipping. distinct, if non-NULL, gets
   the number of distinct UNPERTURBED ranks -- 1 would mean the ranking is not
   ranking, which is what the measure this replaced did. */
void rank_bottoms(double tau, RNG *rng);
size_t rank_lefts(const BottomOrder *bot, double tau, RNG *rng, size_t *distinct);

/* -- Random border sampling (--random_edges mode) -------------------------- */
/* Instead of a Stage A rotation row, borders are drawn directly from the
   canonical seed's edge pool: random corner roles, then a random legal chain of
   14 frame-down (bottom) or frame-left (left column) edges between them. Each
   published border is the best of RANDOM_SIDE_SAMPLES independent samples by
   the same fan-out ranks used for enumerated borders. sample_random_bottom also
   assigns all four corner roles (g_cBL/g_cBR/g_cTL/g_cTR); sample_random_left
   draws only from edges the bottom did not consume. Requires free-edges mode. */
#define RANDOM_SIDE_SAMPLES 32

/* tau is the same selection temperature rank_bottoms/rank_lefts take: at 0 the
   published border is the best of the samples, above 0 it is one of them drawn
   in proportion to exp(rank/tau). */
bool sample_random_bottom(RNG *rng, double tau, BottomOrder *out);
bool sample_random_left(RNG *rng, double tau, const BottomOrder *bot, LeftOrder *out);

/* Validate and resolve any user-pinned corners (g_fixed_corner_pid): each fixed
   role must name a genuine, distinct corner piece; with exactly 3 fixed the 4th
   is auto-assigned. Builds the corner/edge pools if needed. Call once before
   sampling. */
void finalize_fixed_corners(void);

/* Every non-corner edge piece oriented frame-left (frame colour on the left,
   its one inner colour on the right): the pool a left column is drawn from.
   Builds the side pools if needed; returns the count and sets *out. */
int edge_left_pool(const Oriented **out);
/* The same pool oriented frame-up (frame colour on top, the inner colour at
   the bottom): the pieces a top border is made of. */
int edge_up_pool(const Oriented **out);

/* Read the want-th non-comment data row's 256 spins from a Stage A CSV. */
bool read_one_border_row(const char *csv_path, uint32_t want, uint8_t spins[NUM_PIECES]);

/* -- Top-corner supply (--lambda_corners) ----------------------------------- */
/* The beam stops at row 12 at most, so the two top corners are left to Stage C,
   and nothing in the score keeps the pieces they need unspent. With the sides
   fixed (a rotations row, or a complete border), every legal filling of a small
   block against each top corner can be enumerated exactly, and a board can be
   scored by how many of those blocks it can still build from its unused pieces.

   Two templates, shown for TL (TR is the mirror image):

     --clue_corners on                       off
       row 15  corner  w1    w2                corner  w1
       row 14  side    in_a  in_b              side    in_a
       row 13  side    in_c  CLUE

   A BLOCK is the side and inner pieces (5, or 2 unclued) with their spins; the
   top-border cells w are only witnesses that the top border can meet it, and
   serve the joint report. The clued block depends on the clue frame, so it is
   built once per allowed orientation; the unclued one once, in slot 0.

   The score of a child is step(n_TL) + step(n_TR), with n the blocks still
   alive (no piece on the board), capped at 3, and step = -3, +1, +2, +3 for
   n = 0, 1, 2, 3+. Tools multiply it by lambda * u_row, where u_row is the
   standard deviation of the rest of their score, so lambda is in score-SD
   units. At --stop_row 12 a clued block must also meet the exposed tops, since
   the row-13 clues pin nothing and row 12 is built blind to them. */
#define TC_TL              0
#define TC_TR              1
#define TC_MAX_BLOCKS      4096
#define TC_MAX_WIT         32
#define TC_CAP             3
#define TC_LAMBDA_DEFAULT  0.5
#define TC_MAX_THREADS     256
#define TC_NO_PIECE        0xFFFFu

typedef struct {
    uint16_t pid[5];          /* clued: side r14, side r13, in_a, in_b, in_c; unclued: side, in_a */
    uint8_t  spin[5];
    uint8_t  n;               /* 5 clued, 2 unclued */
    uint8_t  nwit;
    uint16_t wit[TC_MAX_WIT][2];   /* (w1, w2); w2 = TC_NO_PIECE unclued */
} TcBlock;

/* One block as the live test sees it: the pieces that must still be unused,
   and the colours it owes row 12 (clued only). */
typedef struct {
    uint64_t mask[4];
    uint16_t blk;
    uint8_t  in_c_bottom;     /* in_c's bottom: meets row 12 at col 1 / 14 */
    uint8_t  side_lo_bottom;  /* side r13's bottom: meets row 12 at col 0 / 15 */
} TcLive;

extern bool     g_tc_clued;                    /* catalog built with the clue template */
/* When set, tc_build pools the edge pieces dealt to the top and to the right:
   each may fill a TR side cell or witness the top border. The beamer sets it
   under --free_edges, where any unused edge may end a row; with the sides
   dealt (off) every tool's catalog is unchanged. */
extern bool     g_tc_pool_top_right;
extern uint8_t  g_tc_slots;                    /* slots built: orientations, or bit 0 */
extern int      g_tc_blk_n[4][2];
extern TcBlock  g_tc_blk[4][2][TC_MAX_BLOCKS];
extern TcLive   g_tc_live[4][2][TC_MAX_BLOCKS];
extern int      g_tc_live_n[4][2];
extern uint8_t  g_tc_clue_bottom[4][2];
extern double   g_tc_unit;                     /* u_row of the row being expanded */
extern uint64_t g_tc_columns_dead, g_tc_skipped;

/* Enumerate the catalogs from g_spin and the clue table; returns the mask of
   slots in which BOTH corners have at least one block (0 = nothing can close).
   `label` names the input in the log line. */
uint8_t tc_build(uint8_t orient_mask, bool clued, const char *label);
/* Can this column's side piece(s) at rows 14 (and 13) be used by some block in
   some built slot? True when the column does not reach them. */
bool    tc_left_ok(const LeftOrder *lft);
/* Per-configuration live lists for the given column. Returns the mask of slots
   whose TL and TR both keep a block alive against `used` (the pieces already
   spent or reserved before the search starts). */
uint8_t tc_config(const LeftOrder *lft, const uint64_t used[4]);

/* u_row: tc_acc(rest of score) per child, tc_close_row per row; tc_unit(row) is
   the previous row's spread, else this row's, else the nearest measured row,
   else 1 nat. The table persists across configurations. */
void    tc_acc(double pre);
void    tc_close_row(int row);
double  tc_unit(int row);

/* Stop-row report: n_TL | n_TR << 2 | joint << 4 for one emitted board. */
uint8_t tc_board_code(int orient, const uint64_t used[4], const uint8_t rtop[PUZZLE_SIDE], bool at12);
void    tc_tally(uint8_t code);
/* with_unit: also print the tc_unit table (off for a caller that calibrates
   u_row itself). */
void    tc_print_summary(uint32_t stop_row, bool with_unit);
/* The emitted boards' corner tallies: boards, boards with no TL / no TR block
   alive, with both alive, with a piece-disjoint TL+TR pair. */
void    tc_hist_get(uint64_t *boards, uint64_t *tl_dead, uint64_t *tr_dead,
                    uint64_t *both, uint64_t *joint);

static inline int tc_slot_of(int orient) { return g_tc_clued ? orient : 0; }

static inline bool tc_alive(int s, int k, int i, const uint64_t used[4],
                            const uint8_t rtop[PUZZLE_SIDE], bool at12) {
    const TcLive *L = &g_tc_live[s][k][i];
    if ((L->mask[0] & used[0]) | (L->mask[1] & used[1]) |
        (L->mask[2] & used[2]) | (L->mask[3] & used[3])) return false;
    /* Pooled top/right edges: a top-border witness may already sit on the right
       column, so the block also needs one witness pair still unused. Never the
       case when the sides are dealt (witnesses are top pieces, the right column
       takes right pieces), so the stock tools are unchanged. A block whose
       witness list was truncated (TC_MAX_WIT) may have a free pair that was not
       stored, so it is never killed this way. */
    if (g_tc_pool_top_right) {
        const TcBlock *b = &g_tc_blk[s][k][L->blk];
        if (b->nwit >= TC_MAX_WIT) return true;
        bool free_pair = false;
        for (int u = 0; u < b->nwit && !free_pair; u++)
            free_pair = !used_test(used, b->wit[u][0]) &&
                        (b->wit[u][1] == TC_NO_PIECE || !used_test(used, b->wit[u][1]));
        if (!free_pair) return false;
    }
    if (!at12 || !g_tc_clued) return true;
    if (k == TC_TL) return rtop[1] == L->in_c_bottom && rtop[0] == L->side_lo_bottom;
    return rtop[PUZZLE_SIDE - 2] == L->in_c_bottom && rtop[PUZZLE_SIDE - 1] == L->side_lo_bottom;
}

/* Alive blocks of corner k in slot s, counted up to `cap`. The clue's own
   junction with row 12 is a board-level fact: miss it and no block can help. */
static inline int tc_count(int s, int k, const uint64_t used[4],
                           const uint8_t rtop[PUZZLE_SIDE], bool at12, int cap) {
    if (at12 && g_tc_clued && rtop[k ? PUZZLE_SIDE - 3 : 2] != g_tc_clue_bottom[s][k]) return 0;
    int n = 0;
    for (int i = 0; i < g_tc_live_n[s][k] && n < cap; i++)
        if (tc_alive(s, k, i, used, rtop, at12)) n++;
    return n;
}

/* step(n_TL) + step(n_TR) in -6..+6. A board with no orientation yet (only
   possible before its clues commit it) takes its best built slot. */
static inline int tc_step_sum(int orient, const uint64_t used[4],
                              const uint8_t rtop[PUZZLE_SIDE], bool at12) {
    static const int8_t step[TC_CAP + 1] = { -3, 1, 2, 3 };
    int best = -6;
    for (int s = 0; s < 4; s++) {
        if (!(g_tc_slots & (1u << s))) continue;
        if (g_tc_clued && orient >= 0 && s != orient) continue;
        int v = step[tc_count(s, TC_TL, used, rtop, at12, TC_CAP)]
              + step[tc_count(s, TC_TR, used, rtop, at12, TC_CAP)];
        if (v > best) best = v;
    }
    return best;
}

#endif /* E555_DATABASE_V1_H */
