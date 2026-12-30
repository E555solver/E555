#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
E555_topper.py -- Stage C break-minimizer: push breaks to the NEAREST corner.

WHAT IT DOES

    Takes partial (or complete-but-broken) Eternity II boards and re-places
    pieces with Google's OR-Tools CP-SAT solver to minimize the number of
    edge mismatches ("breaks"), while herding the unavoidable ones toward
    the closest corner of the board, where later stages can attack them.

    The pull is toward the NEAREST corner, not a single hard-coded one, so the
    longest trip a break can face is 7 rows + 7 columns instead of 15 + 15, and
    the four corners share the load. --side then chooses WHICH border band is
    opened for mutation, so breaks stranded on the left or the bottom can be
    attacked where they are instead of being dragged across the whole board.
    --pull_to top_centre pulls them instead to the two middle cells of the top
    border (row 15, columns 7-8), where a beamer --sideburns board keeps its
    breaks; --pull_to box:R0-R1,C0-C1 to any rectangle (rows first, then
    columns; row 0 is the bottom, column 0 the left).

EXAMPLE RUNS

    # The final push of a top sliding window (see the STRATEGY GUIDE below):
    #   open the top 4 rows, herd breaks up into the top corners.
    python3 E555_topper.py seed_Edge5.txt board.csv topped.csv \
            --side T --band_depth 4 --threads 8 --verbose

    # Clean-up pass: fold whatever is left into the top-right corner, and ask
    # for the 3 best genuinely-different boards to carry into the next step.
    python3 E555_topper.py seed_Edge5.txt topped.csv corner.csv \
            --side TR --band_depth 4 --top 3

    # Recover breaks stranded on a side the top window never opened.
    python3 E555_topper.py seed_Edge5.txt corner.csv left.csv \
            --side L --band_depth 4

    # Solid mode: the most pieces with no break, fast (many boards) ...
    python3 E555_topper.py seed_Edge5.txt partials.csv solid.csv \
            --solid --clue_center --time_limit 5 --threads 1
    # ... and thorough (an elite board, one layer of its pieces free too).
    python3 E555_topper.py seed_Edge5.txt elite.csv solid249.csv \
            --solid --halo 1 --solid_min 249 --clue_center --time_limit 600 --threads 4

THE MODEL

    - Constraint formulation: the board is a grid of (piece, rotation, four
      edge colors) variables; domain filtering enforces edge matching and
      the frame rule (grey edges only on the outer border).
    - Lexicographic objective, via dominating weights, in strict priority:
        1. minimize the total number of breaks globally;
        2. push unavoidable breaks toward the nearest horizontal border
           (top for the upper half, bottom for the lower half);
        3. slide the remainder toward the nearest vertical border
           (right for the right half, left for the left half).
      Together, (2) then (3) mean "go to the closest corner".
    - Iterative solving: the outermost rows/cols of the open band can be
      locked empty (--locked_rows) while the rest mutates (--band_depth),
      enabling the sliding-window strategy below.
    - Beam search: --top N emits N genuinely DIFFERENT near-optimal
      boards (see --beam_diff / --beam_slack), not N successive incumbents.
    - Smart scoring: --relax_breaks trades a slightly worse total
      for a longer push (useful in the middle window steps).
    - Chunked CSV reading (--start_row / --num_rows) for Slurm array jobs; writes
      are retried once on transient network-filesystem errors.

VERSION 2 CHANGES

    - --beam_slack is now literally a bound on extra BREAKS, rather than a
      packed-objective offset that accidentally included corner-distance costs.
    - Diversity can be measured by piece only (--beam_diff_mode piece, the
      default: --beam_diff counts distinct PIECE placements, as the flag has
      always promised) or by the full (piece, rotation) placement, which also
      counts a rotation-only change and is therefore a weaker requirement.
    - Later beam ranks are re-hinted from the preceding solution. CP-SAT hint
      repair (--repair_hint) can consume that hint, but is off by default: it
      aborts the process on OR-Tools 9.15.6755.
    - When --top is greater than one, --rank1_fraction can reserve most of the
      board budget for finding a strong first rank instead of dividing time
      equally before the optimum has matured.
    - The stall watchdog resets only on a strict objective improvement.
    - CP-SAT symmetry, linearization, hint-repair, and search-log controls are
      exposed instead of hard-wiring symmetry_level=0.

WHAT IS OPEN FOR MUTATION

    band   = the --side bands, each --band_depth deep
    unused = the outermost --locked_rows rows/cols of those same bands
    free   = band + break cells orthogonally adjacent to the band - unused

    Two rules keep a --side run confined to that side:

      * A break cell only joins the free set if it lies in, or touches, the
        band. A break trapped on the far side of the board stays locked --
        that is what keeps a --side R run a right-side run.
      * An empty cell outside the band stays empty. Only the band, and the
        breaks touching it, are opened; the rest of the board is frozen.

    --locked_rows N actively UNSETS those cells: any piece sitting there is
    lifted to 999 before the model is built, and the cells stay empty for
    this run. Note the lifted pieces do rejoin the free pool -- the solver
    may re-use them elsewhere in the band. The output therefore shows those
    rows as 999 with lots of breaks around them; the next window recovers
    them.

    --holes FILE replaces all of that with an explicit 16x16 0/1 mask (the
    same dialect the ender and the backtracker read, see data/holes_*.csv):
    free = exactly the cells marked 1. --side, --band_depth and the
    break-adjacency rule no longer apply, because the mask already says
    precisely which cells may move. Use it when the region you want is not a
    border band -- an L round a corner, a ragged patch round a cluster of
    breaks, or the interior a band can never reach. --locked_rows is defined
    in terms of the bands, so it cannot be combined with a mask.

SOLID MODE (--solid)

    The most placed pieces with no break: no broken edge anywhere, and cells
    may stay empty. Open: every empty cell, both pieces of every broken joint
    (lifted; a pinned clue stays), plus --holes FILE, else --halo D (D layers
    of placed cells around the empty ones), else a --side band when
    --band_depth is given. A Bool model: one literal per (cell, piece, spin)
    the frame and the fixed neighbours allow, at most one piece per cell and
    one cell per piece, matching colours between open neighbours.

    Two phases per rank: (1) maximise the pieces -- with --solid_min K at
    least K, so INFEASIBLE proves no fill reaches K and nothing is written --
    with 90% of the time; (2) with at least that many pieces fixed, minimise
    the hole bias, 8 per joint between a hole and a piece plus each hole's
    distance to the nearest frame side (holes together first, then near the
    frame: this is the topper), hinted from phase 1. --det_time D bounds each
    board by CP-SAT's deterministic time as well, which repeats exactly at
    --threads 1 with a fixed --rng_seed. Score field = pieces placed. A wide
    region is warm-started from a quick solve of the empty cells alone,
    which is written if the wide solve finds nothing in time.
    Not with --locked_rows or --relax_breaks.

CLUE PIECES

    --clue_center and --clue_corners hold the published Eternity II hint
    pieces at their cells and spins, so a board that arrives from a clued beam
    run does not leave with its clues shuffled away. Without them this tool
    treats a clue like any other piece and will happily move it.

    The beamer can only ever reach the two corner clues on row 2; the other
    two sit on row 13, above any legal stop row, and it merely reserves them.
    This tool sees the whole board, so --clue_corners here enforces all four.

    Orientation is not a choice. A solution rotated 90 degrees still satisfies
    every edge rule but moves the clues, so all four orientations are legal
    and a board commits to one when the beam places its first clue.
    --clue_orient auto (the default) reads that commitment off the input board;
    only a board carrying no clue at all needs an explicit --clue_orient 0..3.

    A clue this run's open region cannot reach -- its cell locked outside the
    band, or its piece stranded on the far side of the board -- is reported and
    skipped, not treated as an error: an early window in a sliding-window
    sweep legitimately cannot touch the rest of the board.

OUTPUT

    One canonical board row per result:  config_id, score, pos[256], rot[256]
    with score = matched internal edges (0..480), junctions touching an
    unplaced cell counted as breaks, so a plain sort -k2,2nr pruning ranks
    these boards. The input row index is appended to the id as `#<row>` when
    not already tagged, and
    `_r<rank>` distinguishes the ranks of a --top beam. --tag_id
    additionally appends `_<score>` to the id (older naming style).

    The break count alone hides what matters between window steps: eighteen
    breaks spread over seven rows is a mess, the same eighteen packed into
    rows 14-15 is nearly finished. `tools/E555_rank.py` derives that from the
    board -- break_rows, span, clean rows per border, solid pieces -- and
    sorts or re-emits the CSV by any of them.

====================================================================================
 *** STRATEGY GUIDE: The Overlapping Sliding Window ***
====================================================================================
To solve the board efficiently without trapping the solver in a greedy dead-end,
you should overlap your work areas. Move the target rows outwards while maintaining
a constant computation size (e.g., a 4-row budget).

Assuming row 0 is the bottom and row 15 is the top, here is how you bring pieces
up from row 9 all the way to the top using overlapping steps (--side T):

Step 1: --band_depth 7 --locked_rows 3
        (Opens rows 9, 10, 11, 12. Rows 13-15 are locked empty)
Step 2: --band_depth 6 --locked_rows 2
        (Opens rows 10, 11, 12, 13. Notice it can still mutate 11-12 to fix mistakes!)
Step 3: --band_depth 5 --locked_rows 1
        (Opens rows 11, 12, 13, 14. Row 15 is locked empty)
Step 4: --band_depth 4 --locked_rows 0
        (Opens rows 12, 13, 14, 15. The final push!)

Then, if breaks remain stuck on a side the window never opened, run a clean-up
pass there: --side L (or R, or B) with --band_depth 4 --locked_rows 0. --side TR
and --side TL open an L-shaped band and drive breaks into that one corner;
--side TB opens both horizontal borders at once, which is the cheapest way to
find out whether the two opposite sides can be re-cut against each other.
====================================================================================
"""
from __future__ import annotations
import argparse, csv, os, signal, sys, threading, time, random
from dataclasses import dataclass
from pathlib import Path
try:
    from ortools.sat.python import cp_model
except ImportError:
    sys.exit("E555_topper.py needs OR-Tools, which is the one non-stdlib\n"
             "dependency in the toolkit:  pip install ortools")
import itertools

_STOP = False
def _request_stop(signum, frame):
    """
    Gracefully handle Ctrl-C so the solver saves its current best progress before exiting.
    """
    global _STOP
    _STOP = True
    print("\n[Ctrl-C] Signal caught. Finishing current board solve then stopping...", flush=True)

# Board and game constants
SIDE, NUM_PIECES, NUM_EDGES, GREY, CSV_UNPLACED = 16, 256, 480, 0, 999
NORTH, EAST, SOUTH, WEST = 0, 1, 2, 3

# Sets for quick topological lookups
CORNER_CELLS = frozenset({0, SIDE - 1, (SIDE - 1) * SIDE, SIDE * SIDE - 1})
BORDER_CELLS = frozenset(c for c in range(NUM_PIECES)
                         if c // SIDE in (0, SIDE - 1) or c % SIDE in (0, SIDE - 1))

# Precompute all valid adjacent junctions (pairs of cells that share a border)
ALL_JUNCTIONS = []
for _cell in range(NUM_PIECES):
    _r, _c = _cell // SIDE, _cell % SIDE
    if _c + 1 < SIDE: ALL_JUNCTIONS.append((_cell, _cell + 1, EAST, WEST))
    if _r + 1 < SIDE: ALL_JUNCTIONS.append((_cell, _cell + SIDE, NORTH, SOUTH))

# ---------------------------------------------------------------------------
# Cost metrics: distance to the nearest corner, split into its two components.
# A cell in the upper half measures up to the top border, one in the lower half
# down to the bottom; likewise left/right. Minimizing the vertical part first
# and the horizontal part second sends a break to the corner closest to it.
# ---------------------------------------------------------------------------
PULL = None     # --pull_to (row0, row1, col0, col1): measure to that rectangle instead

def _v(cell):
    """Rows between a cell and the nearest horizontal border (0..7), or the --pull_to rows."""
    r = cell // SIDE
    return max(PULL[0] - r, 0, r - PULL[1]) if PULL else min(r, SIDE - 1 - r)

def _h(cell):
    """Columns between a cell and the nearest vertical border (0..7), or the --pull_to columns."""
    c = cell % SIDE
    return max(PULL[2] - c, 0, c - PULL[3]) if PULL else min(c, SIDE - 1 - c)

def row_cost(a, b):
    """Combined vertical distance-to-border of two adjacent cells (0..14)."""
    return _v(a) + _v(b)

def col_cost(a, b):
    """Combined horizontal distance-to-border of two adjacent cells (0..14)."""
    return _h(a) + _h(b)

# Both costs peak when both cells sit on the centre lines: 2 * (8 - 1).
MAX_ROW_COST = MAX_COL_COST = 2 * (SIDE // 2 - 1)

# ---------------------------------------------------------------------------
# Border bands: which cells --side opens
# ---------------------------------------------------------------------------
SIDES = {"T": ("T",), "B": ("B",), "R": ("R",), "L": ("L",),
         "TR": ("T", "R"), "TL": ("T", "L"), "TB": ("T", "B"),
         "BR": ("B", "R"), "BL": ("B", "L"), "LR": ("L", "R")}

def band_cells(which, depth):
    """The `depth` outermost rows (T/B) or columns (R/L) of one border."""
    if depth <= 0:
        return set()
    d = min(depth, SIDE)
    if which == "T":
        return {r * SIDE + c for r in range(SIDE - d, SIDE) for c in range(SIDE)}
    if which == "B":
        return {r * SIDE + c for r in range(d) for c in range(SIDE)}
    if which == "R":
        return {r * SIDE + c for r in range(SIDE) for c in range(SIDE - d, SIDE)}
    if which == "L":
        return {r * SIDE + c for r in range(SIDE) for c in range(d)}
    raise ValueError(f"unknown border {which!r}")

def side_cells(side, depth):
    """The union of the bands named by a --side value (e.g. 'TR')."""
    out = set()
    for which in SIDES[side]:
        out |= band_cells(which, depth)
    return out

def read_holes_file(path):
    """Cells marked 1 in a 16x16 0/1 mask; first data line is row 0 (bottom)."""
    values = []
    with open(path) as fh:
        for line in fh:
            if not line.strip().startswith("#"):
                values.extend(line.replace(",", " ").split())
    return {i for i, v in enumerate(values) if int(v) == 1}

def load_clues():
    """The clue table and its helpers, from tools/E555_viewer.py.

    That module is the toolkit's shared Python primitives (tools/E555_rank.py
    imports it the same way), and it holds the one copy of the Eternity II clue
    table -- the one datum where a second, independently typed copy could put a
    wrong piece on a board that still matches every edge. Imported lazily, so a
    run without --clue_center / --clue_corners has no dependency on tools/ and
    still works from a lone copy of this script.
    """
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
    try:
        import E555_viewer
    except ImportError:
        sys.exit("[ERROR] --clue_* needs tools/E555_viewer.py, which holds the "
                 "clue table; run this script from inside the E555 tree.")
    return E555_viewer

def rotate_edges(base, spin):
    """Returns the colors of a piece shifted by a given rotation [0-3]."""
    return (base[(NORTH + spin) & 3], base[(EAST + spin) & 3],
            base[(SOUTH + spin) & 3], base[(WEST + spin) & 3])

def frame_rule_ok(r, c, oriented):
    """Ensures grey edges only ever point to the outside border of the 16x16 grid."""
    n, e, s, w = oriented
    return ((n == GREY) == (r == SIDE - 1) and (e == GREY) == (c == SIDE - 1) and
            (s == GREY) == (r == 0) and (w == GREY) == (c == 0))

def piece_class(tile):
    """Categorizes a tile based on its grey edges (corner, edge, or inner)."""
    g = sum(1 for x in tile if x == GREY)
    return "corner" if g == 2 else "edge" if g == 1 else "inner"

def read_seed(path):
    """Reads the text file containing the piece definitions."""
    with open(path) as fh:
        return [tuple(int(x) for x in line.split()) for line in fh if len(line.split()) == 4]

@dataclass
class Partial:
    config_id: str; pos: list; rot: list

def parse_partial_line(fields):
    """Parses a CSV row into a Partial dataclass."""
    f = [x.strip() for x in fields]
    return Partial(f[0], [int(x) for x in f[-512:-256]], [int(x) for x in f[-256:]])

def broken_junctions(pos, rot, tiles):
    """Identifies mismatching adjacent colors on the current board."""
    col = {pos[p]: rotate_edges(tiles[p], rot[p]) for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    out = []
    for a, b, da, db in ALL_JUNCTIONS:
        if a in col and b in col and col[a][da] == col[b][db]:
            continue
        out.append((a, b))
    return out

def board_metrics(pos, rot, tiles):
    """Returns metrics describing the board's current fitness."""
    br = broken_junctions(pos, rot, tiles)
    if not br:
        return 0, 0, 0, 0
    # The depth heuristic here is strictly for reporting metadata, not the solver weight
    ROWW = MAX_COL_COST + 1
    return (len(br),
            sum(row_cost(a, b) for a, b in br),
            sum(col_cost(a, b) for a, b in br),
            max((ROWW * row_cost(a, b) + col_cost(a, b)) for a, b in br))

def solve_frontier(pos, rot, tiles, free_cells, args, verbose, pins=()):
    """
    The core CP-SAT logic. Builds a constraint model to fill 'free_cells' using available pieces.
    Returns a list of best configurations found to support Beam Search.

    `pins` are (cell, piece, spin) clue triples to hold fixed; main() has
    already dropped any clue this window cannot reach. Pinned cells can never
    differ between beam ranks, so with clues on --beam_diff is effectively
    measured over the unpinned cells.
    """
    model = cp_model.CpModel()
    maxc = max(max(t) for t in tiles)
    piece_at = {pos[p]: p for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    unplaced = [p for p in range(NUM_PIECES) if pos[p] == CSV_UNPLACED]

    free_pieces = unplaced + [piece_at[c] for c in free_cells if c in piece_at]
    dom = {"corner": [], "edge": [], "inner": []}
    for p in free_pieces:
        dom[piece_class(tiles[p])].append(p)
    for k in dom: dom[k].sort()

    def cell_class(cell):
        return "corner" if cell in CORNER_CELLS else "edge" if cell in BORDER_CELLS else "inner"

    # Define variables for piece ID, rotation, and the resulting 4 edge colors for every free cell
    piece_of, rot_of, col_of = {}, {}, {}
    for cell in sorted(free_cells):
        r, c = cell // SIDE, cell % SIDE
        d = dom[cell_class(cell)]
        pv = model.NewIntVarFromDomain(cp_model.Domain.FromValues(d), f"pc_{cell}")
        rv = model.NewIntVar(0, 3, f"ro_{cell}")
        nv, ev, sv, wv = (model.NewIntVar(0, maxc, f"{x}_{cell}") for x in "NESW")

        # Domain filtering: Only allow assignments that satisfy the frame rules (grey edges)
        allowed = [(p, s) + rotate_edges(tiles[p], s) for p in d for s in range(4)
                   if frame_rule_ok(r, c, rotate_edges(tiles[p], s))]
        model.AddAllowedAssignments([pv, rv, nv, ev, sv, wv], allowed)
        piece_of[cell], rot_of[cell], col_of[cell] = pv, rv, (nv, ev, sv, wv)

    # Ensure no piece is used twice
    for kls in ("corner", "edge", "inner"):
        cells = [c for c in free_cells if cell_class(c) == kls]
        if len(cells) > 1:
            model.AddAllDifferent([piece_of[c] for c in cells])

    # Hard clue pins. Every clue cell is an interior cell and every clue piece
    # is an inner piece, so this only ever touches the `inner` commodity, and
    # the AddAllDifferent above already bars a pinned piece from every other
    # free cell -- fixing a clue therefore costs no extra variable and leaves
    # the objective untouched.
    for cell, piece, spin in pins:
        model.Add(piece_of[cell] == piece)
        model.Add(rot_of[cell] == spin)

    fixed_col = {c: rotate_edges(tiles[piece_at[c]], rot[piece_at[c]])
                 for c in piece_at if c not in free_cells}

    def ecolor(cell, d):
        if cell in col_of: return col_of[cell][d]
        if cell in fixed_col: return fixed_col[cell][d]
        return None  # Cell is completely empty and excluded (e.g. from unused_top_rows)

    # One Bool per junction the solver can actually break; junctions between two
    # fixed cells are constants and junctions touching a hole do not constrain.
    breaks = []
    for a, b, da, db in ALL_JUNCTIONS:
        ca, cb = ecolor(a, da), ecolor(b, db)
        if ca is None or cb is None: continue  # Unplaced holes do not constrain
        if isinstance(ca, int) and isinstance(cb, int): continue  # Fixed -> constant

        brk = model.NewBoolVar(f"brk_{a}_{b}")
        model.Add(ca == cb).OnlyEnforceIf(brk.Not())
        model.Add(ca != cb).OnlyEnforceIf(brk)
        breaks.append((brk, row_cost(a, b), col_cost(a, b)))

    # ---------------------------------------------------------
    # WEIGHTING SCHEME
    # ---------------------------------------------------------
    # The three priorities are packed into one integer. For the order to be
    # STRICT, each weight must dominate the largest total its junior terms can
    # reach *summed over every break at once* -- not the largest a single
    # junction can contribute. With n breakable junctions in this model:
    #
    #     w_row > n * MAX_COL_COST
    #     w_b   > n * (w_row * MAX_ROW_COST + MAX_COL_COST)
    #
    # Sizing them from n (rather than from all 480 junctions, as the topper
    # does) and from the corner-pull maxima of 14 (rather than 30) keeps the
    # objective one to two orders of magnitude smaller, which is a materially
    # easier LP relaxation for CP-SAT.
    n = max(1, len(breaks))
    if args.relax_breaks:
        # Smart Scoring: deliberately NOT lexicographic -- 1 break is tradeable
        # for 5 units of row cost (2.5 rows of push), as in the topper. In this
        # mode decode_obj's split is indicative only.
        w_row = MAX_COL_COST + 1                                   # 15
        w_b = w_row * 5                                            # 75
    else:
        # Strict Lexicographic: never trade breaks for position
        w_row = n * MAX_COL_COST + 1
        w_b = n * (w_row * MAX_ROW_COST + MAX_COL_COST) + 1

    def decode_obj(v):
        """Decodes the packed integer objective back into interpretable sub-metrics."""
        B, rem = divmod(v, w_b)
        Pr, Pc = divmod(rem, w_row)
        return B, Pr, Pc

    # Keep the break count as its own expression.  Version 1 constrained the
    # packed objective for lower beam ranks; because that objective also contains
    # corner distance, ``--beam_slack 1`` did not literally mean one extra break.
    # The explicit expression below restores the CLI promise.
    break_count_expr = sum(brk for brk, _rc, _cc in breaks)

    # Objective: minimize breaks; among equal-break boards, pull them to the
    # nearest horizontal border, then along it to the nearest corner.
    obj_expr = sum((w_b + w_row * rc + cc) * brk for brk, rc, cc in breaks)
    model.Minimize(obj_expr)

    # Give the solver a hint based on the starting state of the board
    for cell in free_cells:
        if cell in piece_at:
            p = piece_at[cell]
            model.AddHint(piece_of[cell], p)
            model.AddHint(rot_of[cell], rot[p])
            for d, v in enumerate(col_of[cell]):
                model.AddHint(v, rotate_edges(tiles[p], rot[p])[d])

    # ---------------------------------------------------------
    # ONE SOLVE, with incumbent telemetry and a stall watchdog
    # ---------------------------------------------------------
    class _Tracker(cp_model.CpSolverSolutionCallback):
        """Report only strict objective improvements to the stall watchdog."""
        def __init__(self):
            cp_model.CpSolverSolutionCallback.__init__(self)
            self._t0 = time.monotonic()
            self.last_improvement = self._t0
            self.best_obj = None
            self.found = 0

        def on_solution_callback(self):
            self.found += 1
            obj = int(round(self.ObjectiveValue()))
            if self.best_obj is not None and obj >= self.best_obj:
                return
            self.best_obj = obj
            self.last_improvement = time.monotonic()
            if verbose:
                B, Pr, Pc = decode_obj(obj)
                print(f"      [inc] t={self.last_improvement-self._t0:6.1f}s | "
                      f"open-break={B} | corner-dist={Pr + Pc} "
                      f"({Pr} up/down + {Pc} sideways)", flush=True)

    def run_solve(budget, solve_index):
        """Solve the current model for at most ``budget`` seconds."""
        solver = cp_model.CpSolver()
        if hasattr(solver.parameters, "num_workers"):
            solver.parameters.num_workers = args.threads
        else:
            solver.parameters.num_search_workers = args.threads
        solver.parameters.linearization_level = args.linearization_level
        solver.parameters.symmetry_level = args.symmetry_level
        seed = (args.rng_seed + solve_index if args.rng_seed != 0
                else random.randrange(1 << 31))
        solver.parameters.random_seed = seed & 0x7fffffff
        solver.parameters.max_time_in_seconds = float(budget)
        # OFF BY DEFAULT: on OR-Tools 9.15.6755 this parameter aborts the
        # process -- "Check failed: heuristics.fixed_search != nullptr",
        # SIGABRT, and the board in flight plus every board after it is lost.
        # It fires when the hint violates the model, which is exactly the case
        # this code creates for ranks 2..N: add_state_hint() re-hints the board
        # the freshly added forbid() cut has just outlawed. Measured: --top 8
        # aborts in seconds; --no-repair_hint completes the same run.
        if args.repair_hint and hasattr(solver.parameters, "repair_hint"):
            solver.parameters.repair_hint = True
            solver.parameters.hint_conflict_limit = args.hint_conflicts
        if args.log_search:
            solver.parameters.log_search_progress = True
            solver.parameters.log_subsolver_statistics = args.threads > 1

        tracker = _Tracker()
        done, state = threading.Event(), {"stalled": False}

        def watchdog():
            while not done.wait(0.25):
                if (args.stall_time > 0 and tracker.found > 0 and
                        time.monotonic() - tracker.last_improvement > args.stall_time):
                    state["stalled"] = True
                    if verbose:
                        print("      [!] Strict objective stalled; stopping this rank.",
                              flush=True)
                    solver.StopSearch()
                    return

        w = threading.Thread(target=watchdog, daemon=True)
        w.start()
        status = solver.Solve(model, tracker)
        done.set(); w.join()

        rsn = ("optimal" if status == cp_model.OPTIMAL else
               "infeasible" if status == cp_model.INFEASIBLE else
               "model-invalid" if status == cp_model.MODEL_INVALID else
               "stalled" if state["stalled"] else
               "max-time" if status == cp_model.FEASIBLE else "unknown")
        ok = status in (cp_model.OPTIMAL, cp_model.FEASIBLE)
        return ok, solver, rsn

    def board_from(solver):
        """Reads the free cells out of a solved model onto a copy of the board."""
        state = {c: (solver.Value(piece_of[c]), solver.Value(rot_of[c])) for c in free_cells}
        temp_pos, temp_rot = list(pos), list(rot)
        # 1. Lift every piece the solver was allowed to move, to prevent collisions
        for p in free_pieces:
            temp_pos[p] = CSV_UNPLACED
            temp_rot[p] = 0
        # 2. Apply the solver's chosen placements
        for c, (p, r) in state.items():
            temp_pos[p], temp_rot[p] = c, r
        return (temp_pos, temp_rot), state

    def add_state_hint(state):
        """Hint a complete placement, including colors, for repair search."""
        if hasattr(model, "ClearHints"):
            model.ClearHints()
        elif hasattr(model, "clear_hints"):
            model.clear_hints()
        for c, (p, r) in state.items():
            model.AddHint(piece_of[c], p)
            model.AddHint(rot_of[c], r)
            for d, v in enumerate(col_of[c]):
                model.AddHint(v, rotate_edges(tiles[p], r)[d])

    def forbid(state, k):
        """Require at least k cells to differ from one emitted board."""
        diffs = []
        for c, (p, r) in state.items():
            if args.beam_diff_mode == "piece":
                same = model.NewBoolVar(f"same_{c}_{len(diffs)}")
                model.Add(piece_of[c] == p).OnlyEnforceIf(same)
                model.Add(piece_of[c] != p).OnlyEnforceIf(same.Not())
            else:
                same_p = model.NewBoolVar(f"samep_{c}_{len(diffs)}")
                same_r = model.NewBoolVar(f"samer_{c}_{len(diffs)}")
                same = model.NewBoolVar(f"samepr_{c}_{len(diffs)}")
                model.Add(piece_of[c] == p).OnlyEnforceIf(same_p)
                model.Add(piece_of[c] != p).OnlyEnforceIf(same_p.Not())
                model.Add(rot_of[c] == r).OnlyEnforceIf(same_r)
                model.Add(rot_of[c] != r).OnlyEnforceIf(same_r.Not())
                model.AddBoolAnd([same_p, same_r]).OnlyEnforceIf(same)
                model.AddBoolOr([same_p.Not(), same_r.Not()]).OnlyEnforceIf(same.Not())
            diffs.append(same.Not())
        model.Add(sum(diffs) >= min(k, len(diffs)))

    # ---------------------------------------------------------
    # BEAM: rank 1 is the optimum; each further rank is a board that differs
    # from every earlier one in >= --beam_diff cells and costs at most
    # --beam_slack extra breaks. Successive incumbents of a single search are
    # near-duplicates of the optimum, so they are NOT used as ranks.
    # ---------------------------------------------------------
    ranks = max(1, args.top)
    if ranks == 1:
        budgets = [float(args.time_limit)]
    elif args.rank1_fraction > 0.0:
        first = float(args.time_limit) * args.rank1_fraction
        rest = (float(args.time_limit) - first) / (ranks - 1)
        budgets = [first] + [rest] * (ranks - 1)
    else:
        budgets = [float(args.time_limit) / ranks] * ranks
    results, wall, rsn = [], 0.0, "no-sol"

    for rank in range(ranks):
        ok, solver, reason = run_solve(budgets[rank], rank)
        wall += solver.WallTime()
        if rank == 0:
            rsn = reason
        if not ok:
            if rank == 0:
                results.append((pos, rot))       # Fallback if no solution found
            elif verbose:
                print(f"      [beam] rank {rank+1}: no distinct board within slack ({reason})", flush=True)
            break

        board, state = board_from(solver)
        results.append(board)
        if rank == 0 and ranks > 1:
            # Literal break slack: secondary corner-distance terms cannot spend
            # or steal any part of this allowance.
            best_breaks = sum(solver.Value(brk) for brk, _rc, _cc in breaks)
            model.Add(break_count_expr <= best_breaks + args.beam_slack)
        if rank + 1 < ranks:
            forbid(state, args.beam_diff)
            # The just-emitted solution violates the new diversity cut, but a
            # repair hint is exactly useful here: it asks CP-SAT to make the
            # smallest legal departure rather than restart from a blank phase.
            add_state_hint(state)

    return results, rsn, wall

# ---------------------------------------------------------------------------
# --solid: the most pieces with NO broken edge, holes pulled together and out
# ---------------------------------------------------------------------------
HOLE_SEP_WEIGHT = 8          # one hole/piece joint outweighs any border distance (0..7)

def dist_to_frame(cell):
    """Steps from a cell to the nearest frame side (0 on the frame, 7 at most),
    or to the nearest --pull_to cell."""
    return _v(cell) + _h(cell) if PULL else min(_v(cell), _h(cell))

def real_breaks(pos, rot, tiles):
    """Joints between two PLACED cells whose colours differ."""
    col = {pos[p]: rotate_edges(tiles[p], rot[p]) for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    return [(a, b) for a, b, da, db in ALL_JUNCTIONS
            if a in col and b in col and col[a][da] != col[b][db]]

def hole_bias(pos):
    """(sep, dist) of a board's holes: joints between a hole and a placed piece,
    and the summed distance of the holes to the frame. The bias is
    HOLE_SEP_WEIGHT * sep + dist; smaller is better."""
    filled = {pos[p] for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    sep = sum(1 for a, b, _da, _db in ALL_JUNCTIONS if (a in filled) != (b in filled))
    dist = sum(dist_to_frame(c) for c in range(NUM_PIECES) if c not in filled)
    return sep, dist

def halo_cells(pos, empty, layers, keep):
    """`layers` rings of placed cells around the empty ones (never a cell in keep)."""
    filled = {pos[p] for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    out, front = set(), set(empty)
    for _ in range(layers):
        ring = {n for c in front for n in neighbours(c)} & filled
        ring -= out | keep
        if not ring:
            break
        out |= ring
        front = ring
    return out

def _cp_solve(model, budget, det, args, seed_index, stall):
    """One CP-SAT solve with the run's solver settings and a stall watchdog on
    strict objective improvements. Returns (status, solver)."""
    solver = cp_model.CpSolver()
    if hasattr(solver.parameters, "num_workers"):
        solver.parameters.num_workers = args.threads
    else:
        solver.parameters.num_search_workers = args.threads
    solver.parameters.linearization_level = args.linearization_level
    solver.parameters.symmetry_level = args.symmetry_level
    seed = args.rng_seed + seed_index if args.rng_seed != 0 else random.randrange(1 << 31)
    solver.parameters.random_seed = seed & 0x7fffffff
    solver.parameters.max_time_in_seconds = max(0.05, float(budget))
    if det:
        solver.parameters.max_deterministic_time = max(0.01, float(det))
    if args.log_search:
        solver.parameters.log_search_progress = True

    class _Stall(cp_model.CpSolverSolutionCallback):
        def __init__(self):
            cp_model.CpSolverSolutionCallback.__init__(self)
            self.best, self.last, self.found = None, time.monotonic(), 0
        def on_solution_callback(self):
            self.found += 1
            v = self.ObjectiveValue()
            if self.best is None or v != self.best:
                self.best, self.last = v, time.monotonic()

    cb, done = _Stall(), threading.Event()
    def watchdog():
        while not done.wait(0.25):
            if stall > 0 and cb.found and time.monotonic() - cb.last > stall:
                solver.StopSearch()
                return
    w = threading.Thread(target=watchdog, daemon=True)
    w.start()
    status = solver.Solve(model, cb)
    done.set(); w.join()
    return status, solver

def solve_solid(pos, rot, tiles, free_cells, args, verbose, pins=(), hint=None, count_only=False):
    """Fill the open cells with the most pieces and no broken edge, then, at that
    count, pull the holes together and toward the frame. Returns
    (boards, infos, reason, seconds): one board per --top rank, each with its
    info dict (pieces, bound, status, sep, dist). Under --solid_min a rank that
    cannot reach the minimum is not returned. `hint` is a board (pos, rot) to
    start from instead of the input; `count_only` skips the bias phase."""
    piece_at = {pos[p]: p for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    fixed = {c: p for c, p in piece_at.items() if c not in free_cells}
    pool = [p for p in range(NUM_PIECES) if p not in set(fixed.values())]
    fcol = {c: rotate_edges(tiles[p], rot[p]) for c, p in fixed.items()}
    region = sorted(free_cells)
    regset = set(region)

    def cell_class(cell):
        return "corner" if cell in CORNER_CELLS else "edge" if cell in BORDER_CELLS else "inner"

    m = cp_model.CpModel()
    x = {}
    cell_l = {c: [] for c in region}
    x_at = {c: [] for c in region}
    piece_l = {}
    colterms = {c: [dict() for _ in range(4)] for c in region}
    nbs = {c: [(c + SIDE if c // SIDE < SIDE - 1 else -1), (c + 1 if c % SIDE < SIDE - 1 else -1),
               (c - SIDE if c // SIDE > 0 else -1), (c - 1 if c % SIDE > 0 else -1)] for c in region}
    by_class = {"corner": [], "edge": [], "inner": []}
    for p in pool:
        by_class[piece_class(tiles[p])].append(p)
    for c in region:
        r, k = divmod(c, SIDE)
        for p in by_class[cell_class(c)]:
            for s in range(4):
                o = rotate_edges(tiles[p], s)
                if not frame_rule_ok(r, k, o):
                    continue
                if any(nb in fcol and fcol[nb][(d + 2) % 4] != o[d] for d, nb in enumerate(nbs[c])):
                    continue
                v = m.NewBoolVar("")
                x[c, p, s] = v
                x_at[c].append((p, s, v))
                cell_l[c].append(v)
                piece_l.setdefault(p, []).append(v)
                for d in range(4):
                    colterms[c][d].setdefault(o[d], []).append(v)
    occ = {}
    for c in region:
        occ[c] = m.NewBoolVar("")
        if cell_l[c]:
            m.Add(sum(cell_l[c]) == occ[c])
        else:
            m.Add(occ[c] == 0)
    for lits in piece_l.values():
        m.AddAtMostOne(lits)
    for cell, piece, spin in pins:
        if (cell, piece, spin) not in x:
            return [], [], "clue-unplaceable", 0.0
        m.Add(x[cell, piece, spin] == 1)
    lit_cache = {}
    def lit(c, d, k):                       # 1 iff cell c shows colour k on side d
        key = (c, d, k)
        if key not in lit_cache:
            ls = colterms[c][d].get(k, [])
            if not ls:
                lit_cache[key] = None
            elif len(ls) == 1:
                lit_cache[key] = ls[0]
            else:
                v = m.NewBoolVar("")
                m.Add(v == sum(ls))
                lit_cache[key] = v
        return lit_cache[key]
    sep_terms = []                          # hole/piece joints: 1 - occ, or |occ_a - occ_b|
    for a, b, da, db in ALL_JUNCTIONS:
        ina, inb = a in regset, b in regset
        if ina and inb:
            ka, kb = set(colterms[a][da]), set(colterms[b][db])
            for k in ka:                    # a shows k and b is filled => b shows k
                la, lb = lit(a, da, k), lit(b, db, k)
                m.Add(la + occ[b] <= 1) if lb is None else m.Add(la + occ[b] - lb <= 1)
            for k in kb - ka:
                m.Add(lit(b, db, k) + occ[a] <= 1)
            s = m.NewBoolVar("")
            m.Add(s >= occ[a] - occ[b])
            m.Add(s >= occ[b] - occ[a])
            sep_terms.append(s)
        elif ina and b in fixed:
            sep_terms.append(1 - occ[a])
        elif inb and a in fixed:
            sep_terms.append(1 - occ[b])
    total = sum(occ.values())
    n_fixed = len(fixed)
    bias = HOLE_SEP_WEIGHT * sum(sep_terms) + sum(dist_to_frame(c) * (1 - occ[c]) for c in region)
    if args.solid_min:
        m.Add(total + n_fixed >= args.solid_min)
    hpos, hrot = hint if hint is not None else (pos, rot)
    hint_at = {hpos[p]: (p, hrot[p]) for p in range(NUM_PIECES) if hpos[p] != CSV_UNPLACED}
    for (c, p, s), v in x.items():
        m.AddHint(v, 1 if hint_at.get(c) == (p, s) else 0)
    for c in region:                        # occupancy too, so the hint is a whole start
        m.AddHint(occ[c], 1 if c in hint_at and (c, *hint_at[c]) in x else 0)

    ranks = max(1, args.top)
    if ranks == 1:
        shares = [1.0]
    elif args.rank1_fraction > 0.0:
        shares = [args.rank1_fraction] + [(1 - args.rank1_fraction) / (ranks - 1)] * (ranks - 1)
    else:
        shares = [1.0 / ranks] * ranks
    boards, infos, wall, reason = [], [], 0.0, "no-sol"
    best_first = None

    def det_used(sv):
        try:
            return sv.ResponseProto().deterministic_time
        except Exception:
            return 0.0

    for rank in range(ranks):
        budget = args.time_limit * shares[rank]
        det = args.det_time * shares[rank] if args.det_time else 0.0
        t0 = time.monotonic()
        m.Maximize(total)
        st1, sv1 = _cp_solve(m, budget * 0.9 if budget > 1 else budget, det * 0.9, args, 2 * rank, args.stall_time)
        wall += sv1.WallTime()
        name1 = {cp_model.OPTIMAL: "optimal", cp_model.FEASIBLE: "feasible",
                 cp_model.INFEASIBLE: "infeasible", cp_model.MODEL_INVALID: "model-invalid"}.get(st1, "unknown")
        if rank == 0:
            reason = name1
        if st1 not in (cp_model.OPTIMAL, cp_model.FEASIBLE):
            if verbose and rank:
                print(f"      [beam] rank {rank+1}: no distinct board ({name1})", flush=True)
            break
        count = int(round(sv1.ObjectiveValue()))
        bound = int(round(sv1.BestObjectiveBound()))
        sol = {key: sv1.Value(v) for key, v in x.items()}
        if count_only:
            tpos, trot = list(pos), list(rot)
            for p in pool:
                tpos[p], trot[p] = CSV_UNPLACED, 0
            for (c, p, s), val in sol.items():
                if val:
                    tpos[p], trot[p] = c, s
            sep, dist = hole_bias(tpos)
            boards.append((tpos, trot))
            infos.append({"pieces": count + n_fixed, "bound": max(bound, count) + n_fixed,
                          "status": name1, "sep": sep, "dist": dist})
            break
        # Phase 2: at this count, the fewest hole/piece joints, then holes nearest the frame.
        m2 = m.clone()
        m2.Add(total >= count)
        m2.Minimize(bias)
        m2.ClearHints()
        for key, v in x.items():
            m2.AddHint(v, sol[key])
        left = budget - (time.monotonic() - t0)
        dleft = det - det_used(sv1) if det else 0.0
        st2, sv2 = _cp_solve(m2, max(left, 0.1 * budget), max(dleft, 0.1 * det) if det else 0.0,
                             args, 2 * rank + 1, args.stall_time)
        wall += sv2.WallTime()
        if verbose:             # phase 1's own bias, recounted (its sep literals are unconstrained)
            filled1 = set(fixed) | {c for (c, _p, _s), val in sol.items() if val}
            sep1 = sum(1 for a, b, _da, _db in ALL_JUNCTIONS if (a in filled1) != (b in filled1))
            b1 = HOLE_SEP_WEIGHT * sep1 + sum(dist_to_frame(c) for c in range(NUM_PIECES) if c not in filled1)
            print(f"      [solid] rank {rank+1}: {count + n_fixed} pieces ({name1}, {sv1.WallTime():.1f}s); "
                  f"bias {b1} -> {sv2.Value(bias) if st2 in (cp_model.OPTIMAL, cp_model.FEASIBLE) else b1} "
                  f"({'optimal' if st2 == cp_model.OPTIMAL else 'not proved'}, {sv2.WallTime():.1f}s)",
                  flush=True)
        if st2 in (cp_model.OPTIMAL, cp_model.FEASIBLE):
            sol = {key: sv2.Value(v) for key, v in x.items()}
        tpos, trot = list(pos), list(rot)
        for p in pool:
            tpos[p], trot[p] = CSV_UNPLACED, 0
        state = {}
        for (c, p, s), val in sol.items():
            if val:
                tpos[p], trot[p] = c, s
                state[c] = (p, s)
        sep, dist = hole_bias(tpos)
        # Phase 2 keeps >= count pieces; when phase 1 was not proved it may find more.
        placed = sum(1 for q in tpos if q != CSV_UNPLACED)
        boards.append((tpos, trot))
        infos.append({"pieces": placed, "bound": max(bound + n_fixed, placed), "status": name1,
                      "sep": sep, "dist": dist})
        if rank == 0:
            best_first = count
            if ranks > 1:
                m.Add(total >= best_first - args.beam_slack)
        if rank + 1 < ranks:            # the next rank differs in >= --beam_diff cells
            diffs = []
            for c in region:
                if c in state:
                    p, s = state[c]
                    same = sum(v for pp, ss, v in x_at[c]
                               if pp == p and (args.beam_diff_mode == "piece" or ss == s))
                else:
                    same = 1 - occ[c]
                diffs.append(1 - same)
            m.Add(sum(diffs) >= min(args.beam_diff, len(diffs)))
    return boards, infos, reason, wall

def neighbours(cell):
    """The orthogonally adjacent cells of `cell`, clipped to the board."""
    r, c = cell // SIDE, cell % SIDE
    for nr, nc in ((r - 1, c), (r + 1, c), (r, c - 1), (r, c + 1)):
        if 0 <= nr < SIDE and 0 <= nc < SIDE:
            yield nr * SIDE + nc

def build_free(pos, rot, tiles, side, work_rows, unused_rows, holes=None):
    """
    Determines which cells the solver is allowed to mutate, and which are held
    empty. Returns (free, unused).

    free   = the --side bands, --band_depth deep, plus any break cell that lies
             in or touches those bands, minus the unused region.
    unused = the outermost --locked_rows rows/cols of the same bands: locked
             empty for this run (main() lifts any piece sitting there to 999).

    This does NOT free every break cell on the board, nor every empty cell: a
    break stranded away from the open bands stays locked, which is what keeps a
    one-sided run one-sided.

    A --holes mask replaces the band entirely and is taken literally: no
    adjacency expansion, nothing held empty. The mask has already named every
    cell that may move, so widening it would break the guarantee the caller
    asked for.
    """
    if holes is not None:
        return set(holes), set()

    band = side_cells(side, work_rows)
    unused = side_cells(side, unused_rows) if unused_rows > 0 else set()

    breakc = {c for pair in broken_junctions(pos, rot, tiles) for c in pair}
    adjacent = {c for c in breakc
                if c in band or any(n in band for n in neighbours(c))}

    return (band | adjacent) - unused, unused

def band_map(free, unused, pos):
    """A 16x16 ASCII picture of the open band, printed top row first."""
    occupied = {pos[p] for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    out = []
    for r in range(SIDE - 1, -1, -1):
        line = []
        for c in range(SIDE):
            cell = r * SIDE + c
            line.append("x" if cell in unused else
                        "#" if cell in free and cell in occupied else
                        "o" if cell in free else
                        ".")
        out.append("      " + " ".join(line))
    return ("\n".join(out) +
            "\n      (# open+filled, o open+empty, x locked empty, . locked)")

def solid_board(i, partial, tiles, args, holes, band_given, CL, clue_mask, write_row, tally):
    """--solid on one input board: open region, clue pins, solve, write."""
    pos, rot = list(partial.pos), list(partial.rot)
    clue_cells, orient = set(), None
    if clue_mask:
        if args.clue_orient == "auto":
            orient, _n = CL.clue_orient(pos, rot, clue_mask)
        else:
            orient = int(args.clue_orient)
        if orient is not None:
            # a clue already right stays where it is: never lifted, never opened
            clue_cells = {c for c, p, s in CL.clue_list(orient, clue_mask)
                          if pos[p] == c and rot[p] == s}
    before = sum(1 for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED)
    lifted = {c for pair in real_breaks(pos, rot, tiles) for c in pair} - clue_cells
    for p in range(NUM_PIECES):
        if pos[p] in lifted:
            pos[p], rot[p] = CSV_UNPLACED, 0
    empty = {c for c in range(NUM_PIECES)} - {pos[p] for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED}
    if holes is not None:
        extra = set(holes)
    elif args.halo:
        extra = halo_cells(pos, empty, args.halo, clue_cells)
    elif band_given:
        extra = side_cells(args.side, args.band_depth)
    else:
        extra = set()
    free = (empty | extra) - clue_cells
    pins = []
    if clue_mask and orient is not None:
        pins, _ok, skipped = CL.clue_pins(pos, rot, free, orient, clue_mask)
        if skipped:
            print(f"[{i:04d}] clue: skip " + "; ".join(why for _c, _p, _s, why in skipped), flush=True)
    start = sum(1 for p in range(NUM_PIECES) if pos[p] != CSV_UNPLACED)
    print(f"[{i:04d}] ID: {partial.config_id:<12} | pieces {before}"
          + (f" ({len(lifted)} lifted at breaks)" if lifted else "")
          + f" | open {len(free)} ... ", end="", flush=True)
    hint, sec0 = None, 0.0
    if free - empty and empty:
        # A wider region starts from the best fill of the empty cells alone,
        # which is quick to find (a fifth of the budget at most).
        quick = argparse.Namespace(**vars(args))
        quick.top, quick.solid_min = 1, 0
        quick.time_limit, quick.det_time = args.time_limit / 5, args.det_time / 5
        qp = [t for t in pins if t[0] in empty]
        qb, qi, _qr, sec0 = solve_solid(pos, rot, tiles, empty - clue_cells, quick, False, qp,
                                        count_only=True)
        if qb:
            hint = qb[0]
            if args.verbose:
                print(f"\n      [solid] start: {qi[0]['pieces']} pieces from the empty cells alone "
                      f"({qi[0]['status']}, {sec0:.1f}s)", flush=True)
    boards, infos, reason, sec = solve_solid(pos, rot, tiles, free, args, args.verbose, pins, hint=hint)
    sec += sec0
    if not boards:
        if reason == "infeasible" and args.solid_min:
            tally["refuted"] += 1
            print(f"none >= {args.solid_min} (proved) {sec:.1f}s", flush=True)
            return
        if reason == "clue-unplaceable":
            print("the clue cannot sit on its cell against its fixed neighbours; skipped", flush=True)
            return
        # Nothing found in time: the fill of the empty cells alone when there is
        # one, else the board as it starts (under --solid_min, only if it reaches K).
        if hint is not None:
            fb, fi, what = hint, dict(qi[0], status=reason, bound=NUM_PIECES), "the fill of its empty cells"
        else:
            sep, dist = hole_bias(pos)
            fb, fi, what = (pos, rot), {"pieces": start, "bound": NUM_PIECES, "status": reason,
                                        "sep": sep, "dist": dist}, "the board as it starts"
        if args.solid_min and fi["pieces"] < args.solid_min:
            tally["open"] += 1
            print(f"none >= {args.solid_min} found, not proved ({reason}) {sec:.1f}s", flush=True)
            return
        boards, infos = [fb], [fi]
        print(f"no solution in time ({reason}); writing {what}", flush=True)
    f = infos[0]
    proved = f["status"] == "optimal"
    tally["proved" if proved else "open"] += 1
    tally["by"][f["pieces"]] = tally["by"].get(f["pieces"], 0) + 1
    print(f"placed {start}->{f['pieces']} "
          + ("(proved the most)" if proved else f"(bound {f['bound']}, {f['status']})")
          + f" | holes: sep {f['sep']}, dist {f['dist']} | {sec:.1f}s"
          + (f" | {len(boards)} ranks" if args.top > 1 else ""), flush=True)
    for rank, ((bpos, brot), info) in enumerate(zip(boards, infos), 1):
        cid = partial.config_id if '#' in partial.config_id else f"{partial.config_id}#{i}"
        if args.top > 1:
            cid += f"_r{rank}"
        if args.tag_id:
            cid += f"_s{info['pieces']}"
        write_row([cid, str(info["pieces"])] + [str(v) for v in bpos] + [str(v) for v in brot])
        tally["written"] += 1

def main():
    """Entry point for parsing arguments and running the CP-SAT processing loop."""
    ap = argparse.ArgumentParser(description="Eternity II Break Minimizer using OR-Tools CP-SAT.")
    ap.add_argument("seed", help="Text file containing piece definitions")
    ap.add_argument("partials", help="Input CSV of partial board states")
    ap.add_argument("output", help="Output CSV for topped-out results")

    # Processing Options
    ap.add_argument("--start_row",  type=int,   default=0, help="First row of the CSV to process (0-indexed)")
    ap.add_argument("--num_rows",   type=int,   default=0, help="Number of rows to process (default 0 = every remaining row)")

    # Spatial Options
    ap.add_argument("--side",       default="T", choices=sorted(SIDES),
                    help="Which border band(s) to open: T B R L (one side), "
                         "TR TL BR BL (L-shaped corner), TB (both horizontal "
                         "borders), LR (both vertical borders).")
    ap.add_argument("--band_depth", type=int,   default=None,
                    help="Depth of EACH open band, in rows (T/B) or columns (R/L) "
                         "(default 4; under --solid: no band unless given).")
    ap.add_argument("--holes", default=None,
                    help="16x16 0/1 mask of movable cells (see data/holes_*.csv). "
                         "Replaces --side / --band_depth and is taken literally; "
                         "cannot be combined with --locked_rows.")
    ap.add_argument("--locked_rows", type=int, default=0,
                    help="Outermost rows/cols of each band to unset (999) and lock empty.")

    # Heuristic & Output Options
    ap.add_argument("--top",        type=int, default=1, help="Beam Search: Output N distinct near-optimal boards per input board.")
    ap.add_argument("--beam_diff", type=int, default=4,
                    help="minimum cells by which emitted ranks must differ")
    ap.add_argument("--beam_diff_mode", choices=("piece", "placement"),
                    default="piece",
                    help="piece (default): ranks must differ in --beam_diff "
                         "distinct PIECE placements. placement: a rotation-only "
                         "change also counts, which is a weaker requirement")
    ap.add_argument("--beam_slack", type=int, default=1,
                    help="literal extra-break allowance for lower ranks")
    ap.add_argument("--rank1_fraction", type=float, default=0.60,
                    help="with --top > 1, fraction of total board time reserved "
                         "for rank 1; 0 restores equal splitting (default 0.60)")
    ap.add_argument("--relax_breaks", action="store_true",
                    help="allow break count to trade against a longer corner push")
    ap.add_argument("--pull_to", default="corner", metavar="SPEC",
                    help="where breaks (--solid: empty cells) are pulled: corner (the "
                         "nearest corner, default), top_centre (row 15, columns 7-8) or "
                         "box:R0-R1,C0-C1 (rows R0..R1, columns C0..C1; row 0 = bottom)")

    # --solid: the most pieces with no broken edge
    ap.add_argument("--solid", action="store_true",
                    help="most pieces with NO broken edge instead of fewest breaks: open "
                         "cells may stay empty; every empty cell and both pieces of every "
                         "broken joint are open, plus --holes, --halo or an explicit band; "
                         "at the best count the holes are pulled together, then to the frame")
    ap.add_argument("--solid_min", type=int, default=0,
                    help="with --solid: ask for at least K pieces; boards that cannot reach "
                         "K are not written (INFEASIBLE is a proof)")
    ap.add_argument("--halo", type=int, default=0,
                    help="with --solid: also open D layers of placed cells around the empty ones")
    ap.add_argument("--det_time", type=float, default=0.0,
                    help="CP-SAT deterministic time per board (counted work, repeats at "
                         "--threads 1 with a fixed --rng_seed); 0 = off")

    # Clue Options: hold the published Eternity II hint pieces in place.
    ap.add_argument("--clue_center", action="store_true",
                    help="Hold piece 138 at the board's centre clue cell and spin.")
    ap.add_argument("--clue_corners", action="store_true",
                    help="Hold the four corner clues at their cells and spins. "
                         "Unlike the beamer, which can only reach the two on row "
                         "2, Stage C sees the whole board and enforces all four.")
    ap.add_argument("--clue_orient", default="auto",
                    choices=("auto", "0", "1", "2", "3"),
                    help="Which of the four board orientations the clues follow. "
                         "auto (default) reads it off each input board.")
    ap.add_argument("--tag_id", action="store_true", help="Also append _<score> to each output config_id (legacy naming).")

    # Solver Options
    ap.add_argument("--time_limit", type=float, default=300.0,
                    help="total seconds per input board, divided over --top ranks")
    ap.add_argument("--stall_time", type=float, default=120.0,
                    help="stop a rank after this long without a strict objective improvement")
    ap.add_argument("--threads", type=int, default=8, help="CP-SAT portfolio workers")
    ap.add_argument("--symmetry_level", type=int, default=2, choices=range(0, 5),
                    help="OR-Tools symmetry handling; 2 is the library default")
    ap.add_argument("--linearization_level", type=int, default=1, choices=(0, 1, 2))
    ap.add_argument("--repair_hint", action=argparse.BooleanOptionalAction, default=False,
                    help="repair the incumbent/previous-rank hint before general "
                         "search; aborts the process on OR-Tools 9.15.6755")
    ap.add_argument("--hint_conflicts", type=int, default=1000,
                    help="conflict budget for hint repair")
    ap.add_argument("--log_search", action="store_true",
                    help="enable CP-SAT progress and per-subsolver logs")
    ap.add_argument("--rng_seed", type=int, default=0, help="base seed (0 = OS entropy)")
    ap.add_argument("--verbose", action="store_true", help="Print detailed solver telemetry")
    args = ap.parse_args()

    if args.pull_to != "corner":
        global PULL, MAX_ROW_COST, MAX_COL_COST
        spec = "box:15-15,7-8" if args.pull_to == "top_centre" else args.pull_to
        try:
            if not spec.startswith("box:"):
                raise ValueError
            rows, cols = spec[4:].split(",")
            r0, r1 = (rows.split("-") + [rows])[:2]
            c0, c1 = (cols.split("-") + [cols])[:2]
            PULL = (int(r0), int(r1), int(c0), int(c1))
        except ValueError:
            sys.exit(f"[ERROR] --pull_to {args.pull_to}: use corner, top_centre or "
                     "box:R0-R1,C0-C1 (e.g. box:15,7-8).")
        if not (0 <= PULL[0] <= PULL[1] < SIDE and 0 <= PULL[2] <= PULL[3] < SIDE):
            sys.exit(f"[ERROR] --pull_to {args.pull_to}: rows and columns must be in 0..15, low-high.")
        MAX_ROW_COST = 2 * max(_v(c) for c in range(NUM_PIECES))
        MAX_COL_COST = 2 * max(_h(c) for c in range(NUM_PIECES))
    band_given = args.band_depth is not None
    if args.band_depth is None:
        args.band_depth = 4
    if args.solid:
        if args.locked_rows:
            sys.exit("[ERROR] --locked_rows empties cells; --solid fills them. Leave it out.")
        if args.relax_breaks:
            sys.exit("[ERROR] --relax_breaks trades breaks; --solid allows none.")
        if args.halo and (args.holes or band_given):
            sys.exit("[ERROR] --halo, --holes and --band_depth each name the extra open cells; give one.")
    elif args.solid_min or args.halo:
        sys.exit("[ERROR] --solid_min and --halo need --solid.")
    if args.halo < 0 or args.solid_min < 0 or args.det_time < 0:
        sys.exit("[ERROR] --halo, --solid_min and --det_time must be >= 0.")
    if not (1 <= args.band_depth <= SIDE): sys.exit(f"[ERROR] --band_depth must be in 1..{SIDE}.")
    if not (0 <= args.locked_rows < args.band_depth):
        sys.exit(f"[ERROR] --locked_rows must be in 0..{args.band_depth - 1} (below --band_depth).")
    holes = None
    if args.holes:
        if args.locked_rows:
            sys.exit("[ERROR] --locked_rows locks the outer part of a --side band; "
                     "with --holes there is no band. Draw the mask you want instead.")
        holes = read_holes_file(args.holes)
        if not holes:
            sys.exit(f"[ERROR] --holes {args.holes} marks no cell as movable.")
    if args.top < 1: sys.exit("[ERROR] --top must be >= 1.")
    if args.beam_diff < 1: sys.exit("[ERROR] --beam_diff must be >= 1.")
    if args.beam_slack < 0: sys.exit("[ERROR] --beam_slack must be >= 0.")
    if not 0.0 <= args.rank1_fraction < 1.0:
        sys.exit("[ERROR] --rank1_fraction must be in [0,1).")

    CL = clue_mask = None
    if args.clue_center or args.clue_corners:
        CL = load_clues()
        clue_mask = ((CL.CLUE_CENTER if args.clue_center else 0)
                     | (CL.CLUE_CORNERS if args.clue_corners else 0))

    master = args.rng_seed if args.rng_seed != 0 else int.from_bytes(os.urandom(4), "little")
    random.seed(master)
    tiles = read_seed(args.seed)
    signal.signal(signal.SIGINT, _request_stop)

    print("\n=== E555 corners ===\n")
    for arg, value in vars(args).items():
        print(f"[cfg] {arg} = {value}")
    if args.solid:
        extra = (f"the {len(holes)} cells of the --holes mask" if holes is not None
                 else f"{args.halo} layer(s) of placed cells around them" if args.halo
                 else f"the {' + '.join(SIDES[args.side])} band, {args.band_depth} deep" if band_given
                 else "nothing else")
        print(f"[cfg] --solid: open = every empty cell, both pieces of every broken joint, "
              f"and {extra}" + (f"; at least {args.solid_min} pieces" if args.solid_min else ""))
    elif holes is not None:
        print(f"[cfg] open cells: {len(holes)} from the --holes mask "
              "(--side / --band_depth do not apply)")
    else:
        print(f"[cfg] open bands: {' + '.join(SIDES[args.side])}, {args.band_depth} deep"
              + (f", outermost {args.locked_rows} locked empty" if args.locked_rows else ""))
    print("[init] starting process loop...", flush=True)

    script_start_time = time.time()
    solid_tally = {"written": 0, "proved": 0, "refuted": 0, "open": 0, "by": {}}
    processed_count = 0
    skipped_count = 0
    short_beams = 0

    # Junctions that can still be matched at all: the ones with both endpoints
    # outside the deliberately-emptied region. The CSV score keeps counting all
    # 480 (unplaced cells count as breaks, as everywhere in Stage C); this is
    # only the honest denominator for the printed telemetry.
    unused_all = side_cells(args.side, args.locked_rows) if args.locked_rows else set()
    max_score = sum(1 for a, b, _da, _db in ALL_JUNCTIONS
                    if a not in unused_all and b not in unused_all)

    with open(args.partials) as src, open(args.output, "w", newline="") as out:
        # lineterminator: the csv module defaults to CRLF, which every other
        # writer in the toolkit overrides.
        writer = csv.writer(out, lineterminator="\n")
        reader = csv.reader(src)
        # --start_row/--num_rows count BOARD rows, not raw CSV lines.
        # bin/E555_backtracker prefixes its output with two '#' header lines,
        # and counting those made the default `--start_row 0 --num_rows 1`
        # select a comment and process nothing -- the same defect as parsing
        # one, one step later. Skipping them here also keeps the promise the
        # whole pipeline rests on: any tool's output feeds any tool's input.
        # --num_rows 0 means every remaining row from --start_row.
        boards = (row for row in reader
                  if row and row[0].strip()
                  and not row[0].lstrip().startswith(("#", "%")))
        stop = None if args.num_rows == 0 else args.start_row + args.num_rows
        iterator = itertools.islice(boards, args.start_row, stop)

        def write_row(out_row):
            # Resilient Write (catches transient NFS/Lustre I/O errors on clusters)
            try:
                writer.writerow(out_row)
                out.flush()
            except IOError as e:
                print(f"\n      [!] Storage I/O Error: {e}. Retrying write in 2s...", flush=True)
                time.sleep(2)
                writer.writerow(out_row)
                out.flush()

        for i, row in enumerate(iterator, args.start_row):
            if _STOP: break
            partial = parse_partial_line(row)
            if args.solid:
                solid_board(i, partial, tiles, args, holes, band_given, CL, clue_mask,
                            write_row, solid_tally)
                processed_count += 1
                continue
            free, unused = build_free(partial.pos, partial.rot, tiles,
                                      args.side, args.band_depth, args.locked_rows,
                                      holes)

            # Lift every piece sitting in the locked-empty region: those cells
            # stay at 999 for this run, and their pieces rejoin the free pool.
            for p in range(NUM_PIECES):
                if partial.pos[p] in unused:
                    partial.pos[p], partial.rot[p] = CSV_UNPLACED, 0

            # Clue pins, resolved AFTER the lift: a clue piece sitting in the
            # locked-empty region has just become unplaced, and the plan has to
            # see it that way.
            pins = []
            if clue_mask:
                if args.clue_orient == "auto":
                    orient, _n = CL.clue_orient(partial.pos, partial.rot, clue_mask)
                else:
                    orient = int(args.clue_orient)
                if orient is None:
                    print(f"[{i:04d}] [WARN] board carries no clue: cannot tell "
                          "which orientation to impose; pass --clue_orient 0..3. "
                          "Solving this board unpinned.", flush=True)
                else:
                    pins, locked_ok, skipped = CL.clue_pins(
                        partial.pos, partial.rot, free, orient, clue_mask)
                    note = "; ".join(why for _c, _p, _s, why in skipped)
                    print(f"[{i:04d}] clue orient={orient} | pin {len(pins)} | "
                          f"locked-ok {locked_ok} | skip {len(skipped)}"
                          + (f" ({note})" if note else ""), flush=True)

            B0, _, _, md0 = board_metrics(partial.pos, partial.rot, tiles)
            start_score = NUM_EDGES - B0

            print(f"[{i:04d}] ID: {partial.config_id:<12} | Score: {start_score}/{max_score} (Breaks: {B0:<3}) | Free Cells: {len(free):<3}... ", end="", flush=True)
            if args.verbose:
                print()
                print(band_map(free, unused, partial.pos), flush=True)

            # Fast path: nothing inside the open region can be improved. A clue
            # that is pinnable but not yet satisfied is such an improvement, so
            # it has to veto the skip -- otherwise a board whose open region
            # happens to be break-free would pass through with its clues still
            # displaced, which is exactly what the pins exist to prevent.
            occupied = {partial.pos[p] for p in range(NUM_PIECES) if partial.pos[p] != CSV_UNPLACED}
            broken = {c for pair in broken_junctions(partial.pos, partial.rot, tiles) for c in pair}
            clue_pending = any(partial.pos[p] != cell or partial.rot[p] != spin
                               for cell, p, spin in pins)
            if not (free & (broken | (set(range(NUM_PIECES)) - occupied))) and not clue_pending:
                results, reason, sec = [(partial.pos, partial.rot)], "clean", 0.0
                skipped_count += 1
            else:
                results, reason, sec = solve_frontier(partial.pos, partial.rot, tiles, free, args, args.verbose, pins)
                if len(results) < args.top:
                    short_beams += 1

            # Output the top N configurations found
            for rank, (pos, rot) in enumerate(results, 1):
                B, _, _, _ = board_metrics(pos, rot, tiles)
                score = NUM_EDGES - B

                # Print terminal info for the Rank 1 (Best) solution
                if rank == 1:
                    if args.verbose:
                        print(f"      -> Best in {sec:.1f}s ({reason}) | Final Score: {score}/{max_score} | breaks left: {B}")
                    else:
                        print(f"Time:{sec:>5.1f}s ({reason}) | Final Score: {score}/{max_score} (Breaks: {B})")

                # Canonical output row: config_id, score, pos[256], rot[256].
                # The id keeps its provenance: `#<row>` marks the input row it
                # came from (unless already tagged), `_r<rank>` separates the
                # ranks of a beam, and --tag_id restores the legacy `_<score>`.
                cid = partial.config_id if '#' in partial.config_id \
                    else f"{partial.config_id}#{i}"
                if args.top > 1:
                    cid += f"_r{rank}"
                if args.tag_id:
                    cid += f"_{score}"
                out_row = [cid, str(score)]
                out_row += [str(x) for x in pos] + [str(x) for x in rot]

                # Resilient Write (catches transient NFS/Lustre I/O errors on clusters)
                try:
                    writer.writerow(out_row)
                    out.flush()
                except IOError as e:
                    print(f"\n      [!] Storage I/O Error: {e}. Retrying write in 2s...", flush=True)
                    time.sleep(2)
                    writer.writerow(out_row)
                    out.flush()

            processed_count += 1

    total_time = time.time() - script_start_time
    print("\n=== run summary ===")
    print(f"[sum] {processed_count} boards processed in {total_time:.1f}s"
          + (f" ({skipped_count} already clean, no solve)" if skipped_count else ""))
    if args.solid:
        t = solid_tally
        by = ", ".join(f"{k}:{v}" for k, v in sorted(t["by"].items(), reverse=True))
        print(f"[sum] --solid: {t['written']} rows written (best per board by pieces: {by or 'none'}); "
              f"{t['proved']} proved the most, {t['open']} not proved"
              + (f", {t['refuted']} proved short of {args.solid_min}" if args.solid_min else ""))
    if short_beams:
        print(f"[sum] {short_beams} board(s) emitted fewer than {args.top} ranks: "
              f"no board >= {args.beam_diff} cells different stayed within "
              f"{args.beam_slack} extra break(s). Raise --beam_slack for a wider beam.")

if __name__ == "__main__":
    main()
