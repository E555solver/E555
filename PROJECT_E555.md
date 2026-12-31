# E555 -- a beam-search pipeline for Eternity II

Technical reference: algorithms, scoring, every tool's options, and file
formats. Measurements quoted here are from the current code unless stated.

## 1. The puzzle

Eternity II is a 16x16 edge-matching puzzle with 256 square pieces. A board is
legal when every one of the 480 interior junctions joins two equal colours and
every outward face carries the frame colour. No complete solution is published;
the best public boards match 470 of 480 junctions. The best boards in this
repository are in `data/best_466.csv` (466/480).

**Colours** (`data/seed_Edge5.txt`, one piece per line, `top right bottom left`):

| colour | role |
|---|---|
| 0 | frame: every outward face |
| 1-5 | frame-interface colours, between adjacent border pieces |
| 6-22 | the 17 inner colours: inner pieces and the inward face of border pieces |

**Pieces**: 4 corners (two frame faces), 56 edges (one), 196 inner pieces (none).

**Clues.** Five published hint pieces, in this repository's numbering (0-based
ids, rows bottom-up, spins counter-clockwise), at orientation 0:

| piece | cell | (row, col) | spin |
|---|---|---|---|
| 138 (centre) | 119 | (7, 7) | 0 |
| 180 | 34 | (2, 2) | 0 |
| 248 | 45 | (2, 13) | 3 |
| 207 | 210 | (13, 2) | 3 |
| 254 | 221 | (13, 13) | 1 |

A board built from our own border does not know which puzzle side is its
row 0, so the clue set is used at all four orientations (`g_clue[4][5]` in
`src/B_beam/E555_database.c`; a quarter-turn maps one orientation to the next).
The centre clue takes one of the cells 119, 120, 135, 136 by orientation; the
corner clues always occupy (2,2), (2,13), (13,2), (13,13), with different pieces.

## 2. Conventions and the board CSV

- Rows and columns are 0-indexed **bottom-up**: row 0 is the bottom border,
  col 0 the left border, cell = `row*16 + col`.
- Spins are counter-clockwise quarter-turns `s` in 0..3: side `d` of a placed
  piece (0 top, 1 right, 2 bottom, 3 left) reads seed side `(d+s) mod 4`.
- **One CSV dialect** connects every tool:

  ```
  config_id, score, pos[0..255], rot[0..255]          (514 fields)
  ```

  `pos[p]` is the cell of piece `p` (999 = unplaced), `rot[p]` its spin.
  Readers take the **last 512 fields** as `pos, rot` and treat anything before
  them as metadata, so every producer's rows parse everywhere (Stage B writes a
  solution index in field 2, or the matched-edge count under `--end_dive`;
  the backtracker's `--resume` rows put a resume identifier third, 515 fields).
  Lines starting with `#` or `%` are comments. `tools/E555_rank.py --out F
  --rescore` rewrites any file canonically with field 2 = matched edges.
- Scores are matched interior junctions, 0..480. A partial board's score counts
  only junctions between two placed pieces.

## 3. The pipeline

```
Stage A  E555_edge_annealer.py   assign the 60 border pieces to sides     -> rotations.csv
         (or beamer --random_edges: sample borders inside Stage B)
Stage B  E555_beamer             beam rows 1..N, exhaustive search to the stop row,
                                 column-major extension, end dives       -> boards
         E555_finalizer          the same machinery restarted from a partial
         E555_roundhouse         turn the board, refill W-wide strips exhaustively
Stage C  E555_distiller.py       screen a corpus with dives, keep the N best
         E555_diver              holes, clues, zero-break rebuild to a stop row, then
                                 end dives + polish on any board; --reopen re-dives
         E555_reflow             the most pieces with no breaks, several fills per
                                 board, and boards with another core
         E555_ender.py           exact CP-SAT regions + redive; never returns worse
         E555_topper.py          CP-SAT break minimizer over border bands
         E555_backtracker        exact / bounded-mismatch DFS; band enumeration
```

Stage B grows every board upward, one complete row at a time, from a fixed
border. It is not exhaustive over configurations: most (bottom, left column)
pairs die within a few rows, so it plays many of them cheaply and keeps the
survivors. Stage C spends real time on few boards.

### 3.1 Recommended workflow

**The beamer's defaults** (2026-12-26) are the setting measured in §5.13:
the centre clue, width 2000, the beam to row 6, exhaustive to row 10, the
column extension. With `--solid --end_dive` a run writes only boards whose
fill reaches 245 solid pieces, dived and walked:

```bash
bin/E555_beamer data/seed_Edge5.txt --random_edges --samples 0 --solid --end_dive \
    --emit_score 460 --db_file chain_center.db --threads 4 --wall_time 3600 --out_dir solid_run
```

On 4 threads that wrote 2400-2800 boards at 460 or more an hour, best 463
(§5.13). The workflow below predates it.

The current production method is a narrow beam to row 6 followed by the
exhaustive backtracker to row 11 (§5.9), with the boards finished by end dives
(§5.11). The backtracker writes hundreds of times more row-11 boards per
core-hour than the beam alone, which rarely reaches row 11 at all (§5.13).

```bash
# Stage A: borders (or skip it: beamer --random_edges)
python3 src/A_border/E555_edge_annealer.py data/seed_Edge5.txt \
    --restarts 16 --steps 500000 --out rotations.csv

# Stage B: beam to row 6, exhaustive search to row 11, dive every board
bin/E555_beamer data/seed_Edge5.txt rotations.csv --start_row R --num_rows N \
    --clue_center --beam_width 10000 --backtrack_row 6 --stop_row 11 \
    --top_bottoms 6 --top_columns 12 --tau_bottoms 0.1 --tau_columns 0.1 \
    --extend_nodes 0 --end_dive 10000 --end_polish 20000 --emit_score 452 \
    --prefix run1 --db_file chain_center.db --out_dir beam_R

# Stage C: keep the best 25, then close them
python3 tools/E555_distiller.py beam_R/*.csv --top 25 --out best.csv
python3 src/C_tail/E555_ender.py data/seed_Edge5.txt best.csv closed.csv --profile deep
```

`--extend_nodes 0` because every stop-row board is dived (§5.10); to stop lower
and keep only boards that grow further, use `--stop_row 9 --backtrack_min_col 3`
instead. The database cache depends on the clue flags, hence its own file.

Measured since then (the agent kit's cloud campaign of 2026-10-28, 4 cores):
dropping the end dives from the beam and handing its partials to the distiller
does better at equal compute. Without the dives a beam covers ~15 border
configurations in 300 s instead of one, and the distiller spends its dives on
the best partials: 40 such cycles gave 464 four times and 463 26 times, against
461-463 from beams that dive every board. `pipeline/run_cycles.sh` runs these
cycles in parallel; its settings block holds every option above. With
`INPUT=FILE` it distils one big file of partials instead, cut once into chunks
of `CHUNK_ROWS` consecutive rows, each one distiller call on one thread
(`--top 50 --probe_per_top 1`, about 51 min a 1000-row chunk), and ranks every
chunk's elites in `elites.csv`.

**Which partials to distil** (`STOP_ROW` x `MIN_COL` of `run_cycles.sh`,
measured 2026-10-31 on 4 threads). Each arm ran whole cycles: a 300 s beam
(`--random_edges --samples 4 --top_columns 4 --beam_width 10000
--backtrack_row 6 --lambda_Mahalanobis 10`), capped at 40000 partials, then the
distiller with `--top 10 --finish_dives 5000 --finish_polish 2000
--probe_per_top 12`. Cycle k of every arm used seed 5000+k, so the arms
sampled the same borders. Compared on the ~4000 complete boards each cycle
finishes and the 120 it probes (one value per cycle):

| STOP_ROW, MIN_COL | cycles | configs / beam | finished >= 460 | finished >= 461 | probed >= 462 | best |
|---|---|---|---|---|---|---|
| 11, 0 | 2 | 11 | 296, 263 | 48, 42 | 15, 15 | 463, 462 |
| 11, 1 | 1 | 14 | 182 | 28 | 7 | 462 |
| 11, 2 | 2 | 15-16 | 105, 97 | 16, 9 | 2, 2 | 462, 462 |
| 10, 5 | 2 | 5 | 87, 69 | 9, 9 | 1, 2 | 463, 463 |
| 10, 4 | 1 | 1 | 48 | 9 | 2 | 462 |
| 9, 6 | 2 | 1 | 20, 26 | 2, 2 | 1, 0 | 462, 461 |

- `STOP_ROW=11 MIN_COL=0`, the default, gave the best boards on every measure,
  and the repeated arms agree between cycles far more closely than the arms
  differ. At row 11 the column filter itself hurts: 11/1 and 11/2 covered more
  borders per beam than 11/0 and still did worse. Below row 11 the gap mixes
  the stop row with border diversity, since at the 40000 cap those beams get
  through only 1-5 configurations.
- The workable pairs are few. Partials per 90 s beam on 4 threads: 11/3 455,
  10/6 403, 10/7 3, 9/7 1488, 9/8 27 (too few to distil); 10/3 1.2 M from 2
  configurations, 9/4 388 k from 1 (too many). Stop row 12 is out of reach at
  this width: 16804 boards reached row 11 in 90 s and none row 12.
- The comparison is per 4-thread slot, and `run_cycles.sh` scales by adding
  slots, so it holds on a bigger machine; a larger `THREADS_PER_SLOT` or
  `BEAM_WALL` gives low stop rows more configurations and may close part of
  their gap. To rerun the grid: one `RUN_DIR` per arm, `MAX_CYCLES=1`, the same
  `RNG_SEED` for every arm, `KEEP_CORPUS=1`, then compare the scores in each
  cycle's `distilled_work/finish.csv` and `probe.csv` (field 2).

`examples/` holds one small script per tool (start with
`examples/01_beamer_quickstart.sh`); `pipeline/` holds long unattended runs
(`run_pipeline.sh`, the board farm `run_farm.py`, the whirlpool, the halo loop
`run_halo.sh`, the topper sweeps and `slurm_wrapper.sh`). Scripts take their
settings as `NAME=value` arguments and pass `--print_cmd` (the beamer and the
finalizer always print their command), so logs record the exact commands.

---

## 4. Stage A -- `E555_edge_annealer.py`

`src/A_border/E555_edge_annealer.py`, standard library only.

### 4.1 Model

A border assigns the 56 edge pieces to the four sides (14 each) and the four
corners to the corners. Each side is a directed multigraph on the
frame-interface colours: every edge piece is one arc (the colour pair it
exposes along the border), and the corners fix the endpoints. A legal ordering
of a side's pieces is exactly an Euler trail of that graph, and the trail count
is exact by the BEST theorem:

```
#trails = t_w(G) * prod_v (outdeg(v) - 1)!
```

with the arborescence count `t_w(G)` a cofactor of the directed Laplacian,
computed by integer Bareiss elimination. The side's count is the number of
orderings Stage B enumerates for it: a border scored `BOTTOM=1152 LEFT=2880`
gives the beamer `bottoms=1152` and `left-cols=2880`.

Simulated annealing with a tabu list (`--tabu`, default 128) swaps edge pieces
between sides, and corner pieces between corners early in each restart
(`--fix_corners 0`). Hard constraints are dominating penalties: degree balance
per side, weak connectivity, the inner-colour inventory (inward faces of the
border cannot exceed the inner pieces' supply), and parity of the surplus.

### 4.2 Objectives

- **Log-sum** (default): maximize `sum_s w_s * log(count_s)`, weights
  `--w_top/--w_right/--w_bottom/--w_left` (default +1 each). A negative weight
  minimizes that side; a zero weight drops it from the objective.
- **Target balancing** (`--target_scale N`): each side is scored by how many
  decades its count sits from its own target `w_s * N`,
  `100 - 25 * sum_s log10(count_s / target_s)^2`; 100 = every side on target.
  The penalty depends only on the ratio, so no side drowns another.

Measured (8 seeds x 100k steps, targets 250/5000/5000/15000 bottom/left/right/top):

| objective | geometric-mean counts T/R/B/L | on-target score |
|---|---|---|
| log-sum, all `w = 1` | 4065 / 1977 / 3033 / 2574 | 42.7 |
| log-sum, `+9/-2/-5/-2` | 4825 / 550 / 449 / 643 | 39.6 |
| `--target_scale 250`, `w` 60/20/20/1 | 5465 / 3019 / 437 / 2720 | 85.8 |

Use log-sum to make every side rich; use targets when the size of each side's
search space matters (a bottom of 5000 with `--top_bottoms 300` searches 6% of
its own space).

### 4.3 Temperature schedule

`--T0/--Tf` are normally left unset and resolved at startup from the starting
state:

- **Cold start** (random border): no sampled move lands feasible, so the
  schedule is anchored to the feasibility cliff, the 45-point gap between the
  best infeasible and the worst feasible score: `T0 = cliff/4 = 11.25`,
  `Tf = cliff/5 = 9`. At 16 restarts x 500k steps this anchor scored a mean of
  8.69 against 8.18 for `T0 = 1000`.
- **Warm start** (`--input`): a probe samples the feasible neighbours and
  measures `sigma`, the standard deviation of their score change. If at most
  25% of them improve the border, it is near an optimum and is *polished*:
  `T0 = 0.5 sigma`, `Tf = T0/20`. Otherwise it is *searched* with the cold
  anchor. (Measured improving shares: 1.4-15.7% on rows that wanted polishing,
  30.6-59.1% on rows that wanted searching.) Polishing at the cold schedule is
  destructive: 0 of 12 restarts matched their input, against 12 of 12 at
  `0.5 sigma`.

### 4.4 Refining an existing border

`--input rotations.csv --row N` starts every restart from data row N of an
earlier output (rows counted from 0 over data lines, as the beamer's
`--start_row`). Without `--row`, every row is refined in parallel and written
back in input order, one output row per input row, id `r<N>`.

- The row is cross-checked against the seed: its trail counts are recomputed and
  must equal its comment's; a mismatch is fatal.
- Corners are kept; `--fix_corners` is refused with `--input`.
- The starting border is eligible as a restart's best, so a refinement never
  returns worse than its input.
- More `--steps` beats more `--restarts`: restarts share the start and diverge
  only by RNG.
- stdout gives one line per row with the before/after score and counts;
  Ctrl-C keeps every finished row.

### 4.5 Two-tall sides (`--double_decker [SIDES]`)

A classic side score says nothing about whether the inner ring under it can be
filled. `--double_decker` (sides: comma list of `TOP`, `RIGHT`, `BOTTOM`,
`LEFT`, or `ALL`; bare = `ALL`) scores each named side by its **two rows**: the
number of layouts of the 14 edge pieces plus an inner piece under each
(cols/rows 2..13 of the second ring), chaining legally. The corner cells of the
second ring belong to fixed 2x2 **corner blocks** (corner, the two edges beside
it, the inner piece diagonal), between which each strip runs.

- **Count (default: the whole pool).** Every free inner piece may go under
  every edge: all inner pieces but the five clues and the corner blocks' own.
  A piece may repeat within a row, which overcounts little with ~190 pieces for
  12 cells. It is the side's `Decker=` figure, typically 10^6-10^7 on a cold
  border; a walk over the placed-edge masks, 5-25 ms a side. Nothing is
  reserved and nothing is marked.
- **Objective** `Score_dd` = mean over the four sides of each side's log
  count (the `Decker=` count on two-tall sides, the trail count elsewhere),
  under the side weights. With `ALL` the search maximizes the number of ways
  the two outer rings can be filled on all four sides.
- **Moves**: edge swaps between sides and corner-block changes (a new block
  piece leaves the pool, so every two-tall side is counted again).
  `--decker_keep_border` forbids every move that changes a side's edge set, so
  the output spins equal the input's.
- **Steps and schedule.** A cold restart first runs the classic walk for
  `--decker_warmup` of its steps (default 0.5) to find a feasible border and
  fixes its corners. The double-decker walk then takes `--decker_steps`, by
  default a quarter of the steps left (a step is ~9 ms): `--steps 40000` is
  20000 classic and 5000 double-decker steps, ~22 s a restart. On a warm start
  it is a quarter of `--steps`. `T0 = 0.3, Tf = 0.01`; `--T0/--Tf` set this
  phase only.

Measured, cold, `ALL`, 8 restarts (mean / best `Score_dd`; 15 is ~3.3e6 layouts
a side, 16 ~8.9e6, 17 ~2.4e7):

| double-decker steps | `T0` | mean | best | time (4 cores) |
|---|---|---|---|---|
| 1000 | 0.3 | 15.16 | 16.17 | 10 s |
| 5000 | 0.3 | 15.59 | 16.09 | 49 s |
| 5000 | 0.1 | 15.64 | 16.29 | 51 s |
| 20000 | 0.3 | 15.81 | 16.75 | 187 s |

Restarts differ by more (14.5-16.8) than steps buy, so spend the time on
restarts (24 of 40k steps: mean 15.69, best 16.43, 135 s). A border with a rich classic side starts higher: eight rows of
`data/annealer_MaxSides.csv` refined with `--input` (2000 steps, 2 restarts)
reached 15.8-17.4, mean 16.7.

**`--decker_reserve K`** (12..32) counts each side from a **reserve** of K
inner pieces the search picks for it, each used at most once, instead of the
whole pool. The count is exact (a memoized walk over placed-edge mask,
used-piece mask and frontier, ~1 ms at K = 24) and far smaller: 12-19 a side at
`ALL`, K = 16; ~45 / ~370 at `TOP`, K = 16 / 24. Use it to name a small set of
pieces a later stage can hold back (the beamer's `--lambda_reserve`, TOP only).

- Each reserve starts **peeled** from the free pool: the pieces taking part in
  the fewest of the pool's layouts are dropped, a share at a time, down to
  K + 6, then one at a time the piece whose loss costs the exact count least;
  4 sets of corner blocks are tried and the best kept.
- Moves add reserve swaps and trades between sides; the schedule is probed per
  restart (`T0` 0.05-0.1) and the walk takes all the steps left.
- With all four sides the reserves compete for the same pieces (64 of 191 at
  K = 16). A reserved piece that no counted layout uses is not written, so a
  side may list fewer than K. `DeckerPool=` gives the whole-pool count beside
  the reserve's.

Limits: each corner block holds one fixed inner piece, so only the strips
between blocks are flexible; clue orientation is not modelled (row 14, cols 2
and 13, sit on the row-13 clues in two orientations); the finalizer keeps a
witness's complete rows.

**What each border carries:**

- the comment: the classic counts (`TOP=...`), `Score=` (the classic score under
  the weights in force), `Score_dd=`, `Decker=T/R/B/L` (the counts, `-` for a
  classic side), `DeckerPool=` (the whole-pool count: the same figure unless a
  reserve is used), and `Board=<name>`, the witness board's id;
- the rotations row, with `--decker_reserve` only: every reserved piece that
  some layout uses and every block's inner piece carries
  its side code in place of spin 0: **1 = TOP** (row 14), **2 = BOTTOM**
  (row 1), **3 = LEFT or RIGHT** (cols 1 and 14);
- a **witness board** in `--decker_out` (default `<out stem>_decker.csv`), in
  the beamer's board format: the border ring plus one layout of each two-tall
  side's inner ring (with no reserve, one found in the free pool, every piece
  used once). It is a finalizer input (§6.6).

Rows with side codes are not turned by `E555_sort_rotations.py` and refused by
`E555_rotate.py --rotations`.

### 4.6 Output and parallelism

Each restart's best border (or each row's, when refining a file) is appended to
the rotations CSV: a `#` comment with the counts and `Score=`, then
`id, spin[0..255]` (60 border spins, 196 zeros or side codes). `--out FILE`
names it; the default is `<stem>_refined.csv` beside `--input`, or
`rotations.csv`. stdout has one line per restart; `--verbose` prints the whole
search, including `BEST,...` lines.

Restarts run as worker processes (`--threads`, 0 = one per core). Each restart
derives its seed from `--rng_seed` and its index, and the parent replays results
in restart order, so the thread count never changes the output.

### 4.7 Options

| option | default | meaning |
|---|---|---|
| `--out FILE` | see 4.6 | rotations CSV to append to |
| `--restarts N`, `--steps N` | 3, 250000 | restarts and steps per restart |
| `--rng_seed S` | 0 = random | master seed |
| `--threads N` | 0 = cores | worker processes |
| `--T0`, `--Tf` | resolved | temperature schedule (4.3) |
| `--input FILE`, `--row N` | -- | refine a row, or every row, of an existing file |
| `--w_top/--w_right/--w_bottom/--w_left` | 1 | objective weights |
| `--target_scale N` | off | target-balancing mode |
| `--tabu N` | 128 | tabu list length (0 = off) |
| `--fix_corners {0,1,2}` | 0 | 0 random corners, 1 edge-commutativity, 2 corner-commutativity |
| `--double_decker [SIDES]` | off | two-tall sides (4.5) |
| `--decker_reserve K` | off | count each two-tall side from a reserve of K pieces, 12..32, and mark them |
| `--decker_steps N` | derived | double-decker steps per restart (4.5) |
| `--decker_keep_border` | off | keep every side's edge set |
| `--decker_warmup F` | 0.5 | share of a cold restart spent in the classic walk |
| `--decker_out FILE` | `<stem>_decker.csv` | witness boards |
| `--verbose` | off | the whole search on stdout |

---

## 5. Stage B -- `E555_beamer`

`src/B_beam/E555_beamer.{c,h}` with the shared `src/B_beam/E555_database.{c,h}`
(seed, catalog, chain database, border enumeration and ranking, top-corner
catalog) and `src/C_tail/E555_dive.{c,h}` (end dives).

```
bin/E555_beamer seed.txt rotations.csv [options]
bin/E555_beamer seed.txt --random_edges [options]
```

### 5.1 The 5-5-5 row decomposition

Every inner row is the configuration's left-column piece plus three 5-cell
segments:

```
 col 0        cols 1-5          cols 6-10         cols 11-15
[left edge]  [A: 5 inner]      [B: 5 inner]      [C: 4 inner + right edge]
```

Segment A is keyed by the colour the left column exposes, B by A's rightmost
colour, C by B's. The right edge piece comes out of segment C's database record.

### 5.2 The chain database

`DB[left][b1][b2][b3][b4][b5]` is a direct-indexed array of all legal
**5-piece horizontal chains**, keyed by the colour to the chain's left and the
five colours it sits on (the exposed tops of the row below). When `b5` is an
inner colour (6-22) a record is five inner pieces; when `b5` is a
frame-interface colour (1-5) it is four inner pieces plus a right-edge
terminal. The colour ranges are disjoint, so one database serves all three
segments, and segment C, whose last bottom colour is always a frame-interface
colour, supplies the right edge automatically.

A record stores each piece as its index inside the (left, bottom)-colour bucket
of the oriented-piece catalog (buckets hold at most 7 orientations, 3 bits
each): about 2 bytes per record. For the official set: **3.12 x 10^9 chains,
6.4 GB**, built in two parallel passes and sorted within each cell by promise
(fan-out, below). The inner part depends only on the seed and the excluded
clue pieces and is cached with `--db_file` (mmapped read-only on later runs);
the border-dependent edge part (~0.2 GB) is rebuilt per border row. A cache
records its exclusion set and a run with different clue flags rebuilds it, so
keep one `--db_file` per clue setting. Record counts: 3.119e9 without clues,
3.042e9 with the centre clue excluded, 2.730e9 with all five.

`fanout[b1..b5]` (15 MB) caches, for every five-colour bottom signature, the
record count summed over the 17 possible left colours: how continuable a set of
exposed tops is, in one lookup.

### 5.3 Border configurations

A **configuration** is one bottom-row ordering and one left-column ordering of
a border row of the rotations file (enumerated as Euler trails of those sides),
plus the top-right corner. The sweep runs `--top_bottoms` bottoms per border
row and `--top_columns` columns per bottom, best-ranked first:

- **Bottom rank**: the log fan-out of the three segments it presents,
  `fanout(rt[1..5]) + fanout(rt[6..10]) + fanout(rt[11..15])`.
- **Column rank**, computed per bottom: (a) the column turned 90 degrees is a
  bottom row for vertical chains, so sliding 5-windows `r = 1..10` are counted
  in the same database (`db_seg_fanout(right[r+4], ..., right[r])`, read
  downward); (b) the exact number of row-1 segment-A chains for this
  (column, bottom) pair. A pair with (b) = 0 cannot complete row 1 and is never
  run.
- `--tau_bottoms/--tau_columns T > 0` replace the greedy head by a sample
  without replacement with probability proportional to `exp(rank/T)`.
- `--bail_columns N` abandons a bottom after N consecutive columns that wrote
  nothing.
- With `--clue_corners`, the two row-2 corner clues pin colours on row 1. An
  exact test (the beam's own database walk, without quotas) drops columns that
  cannot pass row 1 with the bottom; `[sum] border prefilter` reports the counts.

**`--random_edges`** replaces the rotations file: bottoms are sampled as random
legal chains of 14 edges between randomly assigned corners, left columns from
the edges the bottom left, each the best of 32 samples by the ranks above.
`--samples` is the number of bottoms (0 = until `--wall_time` or
`--max_emitted`); corners can be pinned with `--BL/--BR/--TL/--TR`. Free edges
are implied.

**`--exhaust_border_color`** makes every random border use up one frame colour
(the 5 colours on the joints between border pieces, 12 joints each), drawn per
bottom:
- In random mode only the bottom row and column 0 rows 1..S are written, so
  "used up" means every edge piece carrying the colour lies there, neither top
  corner carries it, and BR's top is not it. The right column, the top row and
  the left column above S then see only the other four colours (a plain walk
  uses up a colour once in 4000 borders).
- Why: by the BEST theorem a side's trail count is `t_w * prod_c (d_c - 1)!`
  over its joint colours, so concentrating the joints on fewer colours is what
  makes a frame flexible. Using a colour up gives the free frame (the right
  column from row 1, the top row, the left column above S) about 250 times
  more legal orderings, and the beam, which fills the right column row by row,
  writes about twice as many stop-row boards.
- How: pieces carrying the colour are drawn 16 times as often in both walks;
  a bottom that leaves more of them than the left can hold, a left that leaves
  any unused or puts one above S, and a corner draw that breaks the rule are
  resampled. Each bottom must also admit one such left before it is used.
  Best of 32 by the fan-out ranks as before, so borders stay distinct (1200
  configs: 299 distinct bottoms of 300, 1160 distinct lefts).
- Colour 3 can never be used up (three corners carry it), and corner pins can
  rule out others; the colours left are listed at startup (`[cfg] exhaust
  colours possible`), and the run stops at once only if none is. Colour 2 is
  accepted 1 time in 5: it allows just two corner placements, so its borders
  keep leaving the same edges for the top.
- A bottom that fails 4 colour draws is run as a plain random border, so a
  long run never stops on bad luck. The 20-21 edges carrying a colour must fit
  in 14 + S cells, so below S = 8 most borders are plain.
- `[sum] exhausted colour:` counts the configs by colour, `plain` the fallbacks.
- One colour at most: any two of the five frame colours are carried by at
  least 36 of the 60 frame pieces, while the bottom row and left rows 1..S
  hold at most 31 (the 16 bottom pieces, left rows 1..14 and the TL corner).

**`--free_edges`** lets any unused edge piece end a row on the right (and so any
edge serve the top border later) instead of only the rotations row's right side.

### 5.4 The beam loop

Per configuration, one beam of up to `--beam_width` K boards advances one full
row at a time. The width grows late: K*E/2 at row R-1 and K*E from row R on
(E = `--beam_expand`, default 1, i.e. no widening; R = `--beam_expand_row`, default 7), and the
per-parent cap doubles there.

1. **Expand.** Each board fills its next row A, B, C from the database with
   exact 256-bit piece masks. A first phase scans each cell's records in promise
   order; a second visits the records the first did not reach in a random
   full-cycle order (random start, coprime stride), so no record is tried twice
   for one parent. Work per parent is bounded by `--pool_factor` (child quota,
   x K per row) and a decode budget. **`--bc_window nB,nC`** (default 8,8): while
   the beam is full, up to nB workable B chains x nC C completions are scored per
   A record and the best child kept; while it is below capacity every completion
   is kept, since selection would discard nothing anyway.
   **`--bc_window_accept F`** (default 0.9) keeps that best child with probability
   F and the window's second best otherwise, for variety between runs. The row
   that makes the backtracker's roots (`--backtrack_row`, 5.9) always keeps the
   best: no later beam row selects after it, so only a better root is lost.
2. **Score** (5.5), after the feasibility test (5.6).
3. **Select.** Children are deduplicated by a 64-bit frontier signature (a hash
   of the used-piece set, the exposed tops and the clue orientation, which
   determine a board's entire future), keeping the best copy. If the pool
   exceeds the row width, it is cut to a score band with at most
   `--parent_cap` children per parent plus a random band of `--frac_rand` of the
   width (flat over rows; default 0, none). With clues on, each orientation first
   gets a floor of K/8 in its own score order.
4. **Materialize.** Moves go to an ancestry log from which emitted boards are
   rebuilt; a beam entry is 128 bytes.

An empty child pool ends the configuration (`extinct`). This is not a proof that
the configuration is dead: quotas and the pruned beam bound the search. Boards
completing `--stop_row` (1..13, default 11) are emitted best first with no
lookahead; `--backtrack_row` (5.9) replaces the last rows by an exhaustive
search.

### 5.5 Scoring

A child's score is a sum of terms in nats.

**One-row lookahead.** `log n(A') + log(1 + f_B') + log(1 + f_C')`: the exact
record count of the next row's segment-A cell (its left colour is known) and
the fan-out of the next B and C windows. A zero factor proves the child cannot
complete the next row and rejects it (below the stop row). The fan-out ignores
which pieces are used, so it overcounts, increasingly with depth.

**Dead start.** One part of the gate does look at the used pieces. The next
row's column-1 cell is the only one whose two colours are fixed before that row
is chosen: its left by the border, its bottom by the child. A child with no
unused inner piece for that (left, bottom) pair is rejected, because every A
record of the next row starts with such a piece. The (left, bottom) bucket holds
2.7 pieces on average, so the test costs a few bit tests and runs before the
database probe.

- *How often it fires.* The chance that all of a pair's pieces are already
  placed grows with depth, roughly as (14r/196)^2.7. On the hand beam at
  K = 10,000, these children were 7% of the kept beam at row 5, 23% at row 8 and
  38% at row 10. An exhaustive search above 1.85 M children of that beam
  found that none of the 431,797 such children completed the next row.
- *Where it applies.* The beamer and the finalizer apply it below the stop row.
- *The exceptions.* It is skipped for the row under the stop row with
  `--incomplete_top`, since that stop row may lack column 1 (B+C partials) or
  take its break there. It is also skipped at the backtrack row under
  `--backtrack_unlock_right H,R` with R <= N, because each root gives back
  its band pieces of rows R..N before row N+1 is searched.
- *Cost.* The beamer tests it once per A record, B chain and C chain. An A
  record whose column-1 candidates are all used is dropped before its B and C
  chains are decoded, so the beam rows run faster with the test than without.
- *Measured effect.* Against the build without the test: 30 minutes each, the
  same random borders, K = 10,000, S = 11, `--end_dive 200`, 4 threads.

  | | without | with | paired, better / worse |
  |---|---|---|---|
  | configurations per hour, beam alone | 487 | 572 | |
  | reached row 11, beam alone | 39% | 53% | 45 / 11 |
  | stop-row boards per hour, beam alone | 899 | 1,472 | 67 / 16 (boards found) |
  | configurations per hour, `--backtrack_row 6` | 439 | 503 | |
  | stop-row boards per hour, `--backtrack_row 6` | 80,206 | 102,768 | 169 / 47 (boards found) |
  | boards >= 456 per hour, `--backtrack_row 6` | 227 | 359 | |

  The best dive per configuration was higher on 40 configurations and lower on
  16 for the beam alone, and 38 against 14 with `--backtrack_row 6`.

**Closure** (`--lambda_J`, default 1.0). Let `S_c` be the free half-edges of
inner colour `c` (5.6) and `2A = sum_c S_c`. Every free half-edge must meet
another of its colour; of the `(2A-1)!!` pairings, `prod_c (S_c - 1)!!` are
colour-consistent:

```
P = prod_c (S_c - 1)!! / (2A - 1)!!
```

By Stirling, `log P` is, up to a constant at fixed depth, `-A * H(pi)` with
`pi_c = S_c / 2A`. The term is

```
J_conc = A_tot * KL(pi || uniform)          (rewards concentrated colour mixes)
J_dem  = sum_c D_c * log(R_c / Rbar)        (penalizes demand for a colour in short supply)
```

with `D_c` the colours the board owes and `R_c` the remaining supply. Both carry
their own depth dependence; there is no schedule.

**Mahalanobis correction** (`--lambda_Mahalanobis`, default 1.0). `x` is the
17-vector of inner-colour faces used by the `n` placed inner pieces, out of a
population of M = 196 with totals `t`. Under uniform sampling without
replacement, `E[x] = (n/M) t` and `Cov[x] = fn * (M sum_i f_i f_i^T - t t^T)`
with `fn = n(M-n) / (M^2 (M-1))`. The term is the normalized distance
`d2n = D^2 / E[D^2]` in the 16-dimensional Helmert contrast space, standardized
by the mean and SD of `d2n` over the previous row's children of the same
configuration (the run's pooled row spread when a row has fewer than 64
samples): `+lambda * (d2n - mu) / sigma`. A positive lambda rewards atypical
colour consumption. It correlates about 0.88 with closure; `--lambda_J 0` or
`--lambda_Mahalanobis 0` leaves the other term alone. The backtracker's roots
are ranked without it unless `--root_with_Maha` is given (5.9).

`--lambda_corners` (5.12) and `--lambda_reserve` (5.12) add further terms in
units of the row's score SD.

### 5.6 Colour parity

For every inner colour, `S_c = total_c - consumed_c - required_c`, where
`required` counts the exposed tops plus every committed future interface (left
column, right edges, top border). Every face of an unplaced piece is matched to
a requirement or paired inside the unfilled region, so `S_c >= 0` is necessary.
It is tested for every child and at every completed row of the backtracker.

The evenness half of the test never fires: each legal placement changes every
`S_c` by an even amount, so `S_c = total_c - B_c (mod 2)` (`B_c` = edge pieces of
inner colour `c`) is fixed by the seed. The `S_c >= 0` half rarely fires either
(634 cuts in 339 M backtracker nodes); the pruning comes from piece fit.

Under `--free_edges` the demands stay exact without knowing which edge ends up
on which side: an edge piece exposes its one inner colour inward in either role.
The beamer and the finalizer always keep this accounting.

### 5.7 Clues in the beam

`--clue_center` forces piece 138 onto its cell; `--clue_corners` forces the two
row-2 corner clues and reserves the two on row 13 (never pinned). Clue pieces
are excluded from the database and placed by a pinned walk.

A board is uncommitted until it places its first clue, then owes that
orientation for good; the orientation joins the dedup signature. A clue also
pins the colour its bottom face needs on the row below, so it constrains the
search one row early (the pin is applied while generating, not as a filter).
The centre clue sits on row 7 (orientations 0, 3) or row 8 (1, 2), so it pins
row 6 or 7. `--pin_clue N` (1..4: centre at (7,7), (7,8), (8,8), (8,7)) searches
one frame instead of all four and implies `--clue_center`; 0 hedges over all.
`E555_CLUE_DEBUG=1` prints the pin schedule.

With `--clue_corners` every written board also carries its orientation's two
row-13 clue pieces at their cells, so later stages build around them (unless
`--stop_row 13` searched those cells).

**`--free_top_clue`** (with `--clue_corners` and `--backtrack_row`): the
row-13 clues pin two cells the column-major extension (5.10) must fill, and the
colours of the cells around them. With this flag the extension treats both
cells as ordinary cells, and:

- the **top-left** clue (13,2) is free: the extension may place it on any cell
  above the stop row, in any rotation. If it does not, the clue goes on its
  home cell only if that cell is empty and it matches every placed neighbour;
  otherwise it is left unplaced for the dives and the tail;
- the **top-right** clue (13,13) stays held through the extension, so it never
  lands in the left columns, and is then left off the board: the dives place it
  among the open cells, which the column-major extension leaves in the
  top-right corner, on its own cell or not.

Rows up to the stop row hold both clues in reserve. Corner-seeded dive copies
(5.11) find a board's clue frame from its (13,2) clue, so a board whose
top-left clue is not home gets none.

### 5.8 What a stop-row board carries

Rows `0..stop_row`; in rotations mode also the configuration's whole left
column and the top-right corner (the configuration fixed them, and the beam
never places them elsewhere); the row-13 clues under `--clue_corners`; and,
under `--backtrack_row`, the column-major extension above the stop row (5.10).
The right column and the top border above the stop row are left empty: the
rotations file fixes which pieces go there, not their order.

Under `--backtrack_unlock_right H,R` (5.9) a board carries only the block (rows
`0..R-1` whole, rows `R..stop_row` x columns `0..15-H`) and the layered
extension's prefix (5.10). With `--clue_corners` it also carries the corner
clues whose cells lie in the band. Nothing else is written: not the right
column from row R, the left column above the block, the TL and TR corners, nor
(R = 0 only) the rest of the bottom row and the BR corner.

### 5.9 Exhaustive search to the stop row (`--backtrack_row N`)

Past row 6 or 7 the beam keeps a small share of the legal boards, while an
exhaustive search from those boards is cheap because its tree dies out within a
few rows. With `--backtrack_row N` (1..stop_row-1):

1. rows 1..N-1 are the ordinary beam;
2. row N is an ordinary beam row (lookahead, `--bc_window`, frontier dedup) and
   its best `--backtrack_row_factor` M x width boards, chosen by the beam's own
   selection (per-parent cap, random band), are the **roots**, in rank order
   (default M = 2). `--pool_factor` then sets how many candidates the roots are
   chosen from, not how many there are. With M = 0, the behaviour before the
   flag, row N is expanded like a stop row and every candidate is a root, kept
   raw without frontier dedup: up to `--pool_factor` x width roots, mostly
   siblings that differ only in the last segments of row N.
   **Root ranking.** Under M > 0 row N is scored without the Mahalanobis
   correction: lookahead and closure only (`--lambda_J` as given), and
   `roots_Maha=off` in the `[cfg]` line. The correction trades room in the next
   rows for room later; above the roots every row is searched exhaustively, so
   that room is what the search turns into boards. `--root_with_Maha` keeps it.
   Measured on the route of 3.1 (stop row 11, backtrack row 6, 15 minutes per
   arm, 4 threads), ranking the roots by `--lambda_J 1 --lambda_Mahalanobis
   -0.25` instead of the beam's own weights:

   | beam weights | stop-row boards, paired better / worse | row-11 boards | best dive, better / worse | time per configuration |
   |---|---|---|---|---|
   | J1 M1 | 121 / 32 | +16% | 40 / 22 | +7% |
   | J3 M2 | 147 / 26 | +22% | 49 / 24 | +7% |

   The root ranking applied, Mahalanobis 0, was not run; offline, on children
   labelled by exhaustive search, it kept about three quarters of that gain;
3. rows N+1..stop_row are searched exhaustively from every root, cell by cell in
   row-major order: col 0 is the fixed left column, cols 1-14 take every unused
   inner orientation matching left and bottom, col 15 every unused right edge of
   the border's pool (every edge under `--free_edges`).

A path ends when a cell has no fitting piece, a completed row fails the colour
test (5.6), or, under `--lambda_corners`, a completed row leaves neither top
corner buildable. Clue pins are enforced; an uncommitted board branches once
per orientation that owes a pin on the row. **Every** board completing the stop
row is written, root by root, exact duplicates dropped, with no cap per
configuration (bound the run with `--max_emitted`, checked after each root).
Nothing past row N is scored or selected, so the output of the search does not
depend on the thread count.

**Top-row near duplicates** (on by default; `--no_top_dedup` turns it off;
in its own form under `--sideburns`, 5.10).
Consecutive stop-row boards of the search usually share all their lower rows
and differ in a piece or two of the top row. A board whose top row repeats the
previous board's columns 1..K (`K` = `--backtrack_min_col`, 0 without it) and
differs from it in at most one other cell (columns K+1..15) is dropped before
its extension and dives: if the previous board could not fill the columns,
its near twin will not either, and if it could, the twin would repeat its
extension and dives. The reference is the last stop-row board not itself
dropped, written or not, so a run of near twins is measured against its first
member. A board with a new piece in columns 1..K is never dropped. The
reference is cleared at the rows where a subtree may be handed to another
thread (below), so the output stays independent of the thread count; the first
board after such a row is always kept. Dropped boards count as found and are
reported as `near_dups`.

**One-break stop rows (`--incomplete_top`).** With `--backtrack_row`, the flag
no longer writes the beam's segment partials. Instead the search also writes
stop rows with **exactly one** broken joint, a near-miss population far larger
than the perfect one.

- **Where the break goes.** It sits on stop-row column `c` in `K+1..15`. At an
  inner cell it is a piece that matches the cell below but not its left
  neighbour, or the left neighbour but not the cell below. At column 15 it is
  the left joint only: the frame stays clean. A clue cell holds its clue.
  Under `--backtrack_unlock_right` the stop row ends at column W, and the break
  sits anywhere on columns 1..W (column 1's left joint included, against the
  frame); K does not limit it there.
- **What stays clean.** Rows below the stop row and the rest of the row are
  break-free.
- **Search order.** At each cell the break candidates come after every matched
  piece.
- **The colour test.** The test (5.6) lets exactly the two colours of the
  broken joint be odd. So every such board needs a second break touching them
  later, and 479 is out of reach by parity.
- **The extension.** It runs as for perfect boards, and the
  `--backtrack_min_col` cut applies.
- **The near-duplicate filter.** It skips these boards. The partial dedup
  replaces it: a board is dropped when an earlier one has the same pieces
  below the stop row and a stop row (columns 1..15, or 1..W under unlock;
  rotations ignored) that differs in at most one cell. This runs when roots are written, in rank
  order, so the output does not depend on the thread count.
- **Output.** The boards go to `<...>_partial.csv` (no `_partial_B.csv`),
  counted as kind `1brk` in `[sum] partials:`. `[sum] one-break stop rows:`
  gives found, below min_col and written; `[dfs]` gives `breaks=` and
  `breaks_below_min_col=`. Perfect-board counts (`found`, `below min_col`,
  `emitting`) leave them out.
- **Cost.** They cost far more than perfect boards. Measured at width 5000,
  stop row 10, K = 3, on 4 threads:
  - search: 18.7 M one-break rows per configuration, against 52 k perfect ones;
  - min_col cut: 98% of them fall below it;
  - dedup: 124 k are written after it;
  - time: the backtrack took 43 s instead of 0.5 s.
- **Under `--end_dive`.** Each configuration's one-break boards are dived (and
  polished, with `--end_polish`) as a batch of their own, after the perfect boards. They are written
  best first to `_partial.csv` as `config_id, matched, pos, rot` and are kept
  out of the completions file's counts, `[sum] scores:` and best-board list.
  Their histogram is its own `[sum]` line, and `[sweep]` shows
  `partial_best=`. Their extension, past column K, may also take one break
  (5.10). Both batches share the dive engine: the `--emit_score` keep
  threshold, the `--max_emitted` cap on dived boards, `dived` in `[sum] boards:`
  and the `[dive]` summary.
- **Their own budget (`--max_partials N`, default 2,000,000 with
  `--incomplete_top`).** With `--max_partials 0`, `--max_emitted` counts
  perfect and one-break boards together, and the far more numerous one-break
  rows can fill it from the first roots. With N > 0, `--max_emitted` counts perfect
  boards only, and at most N one-break boards are written (under `--end_dive`:
  the first N are dived, so their queue stays bounded). The cap is applied in
  rank order when roots are written, so the files do not depend on the thread
  count; once it is reached the search stops looking for one-break rows
  (`[sum] max_partials N: reached`). It also caps the beam's segment partials
  without `--backtrack_row`.

**Parallelism.** Threads claim roots in rank order within a window; a root's
boards are written once it and all earlier roots are done. A thread that finds
nothing to claim is *hungry*, and a search reaching a row boundary (rows
N+1..N+3) while a thread is hungry hands its subtree to a job queue, leaving a
placeholder in its output. Outputs are flattened placeholder by placeholder, so
file and counts equal the serial search's. On two-socket machines set
`OMP_PROC_BIND=close OMP_PLACES=cores`.

**Hinges (`--emit_hinges N`).** A configuration that spends its whole
`--time_limit` in the search usually sits on a few rows that accept far more
rows above them than their peers. The flag finds those rows, without changing
the search or its output.
- **What is counted.** A **hinge** is a node of the search: an accepted row r,
  N <= r < S (the root included), on its fixed rows below. Its **sets** are the
  rows the search accepted above it, rows r+1..S, every row check passed. Its
  other counts:
  - **stop:** the clean stop rows among them;
  - **distinct:** the distinct stop rows among those, estimated by a 256-register
    HyperLogLog (~6% error). Many stop rows but few distinct ones means the same
    tops reached through interchangeable middle rows;
  - **kept:** the stop rows written or dived, after min_col, the score floor and
    the near-duplicate filter;
  - **breaks:** one-break stop rows (`--incomplete_top`);
  - **cut:** 1 when the search stopped early (time, budget or signal) while the
    node was open, so its counts are lower bounds. Those are the hinges the time
    limit hides.
- **Exact at any thread count.** A node whose subtree is handed to another
  thread collects the counts of every job below it before it is ranked, so the
  files are the same at any thread count unless a node was cut.
- **Ranking and output.** Nodes rank by sets within their row, since subtree
  sizes are not comparable across rows. Ties go to more stop rows, then the
  earlier configuration and root.
  - After every N configurations (and at the end), the best node of each row
    over those N is appended to `<out_dir>/beam_hinges_<S>.csv`.
  - At the end, the run's best 10 per row go to `beam_hinges_<S>_best.csv`.
  - A line is `config, row, sets, stop, distinct, kept, breaks, cut, levels`,
    then the board: rows 0..r, plus the cells the beamer always writes (the
    left column and the top-right corner under `--random_edges`). `levels` is
    the sets by row, r+1..S, joined by `/`. Every tool reads the board as a
    partial (the last 512 fields).
- **Re-searching a hinge.** Lock it below row r+1 with the finalizer
  (`--finalize_from`), whose beam ranks the fillings above it, or send it to
  the diver.
- **Log.** `[hinge]` under `--verbose` gives each configuration's best per row
  as sets/stop/distinct/kept. `[sum] hinges:` gives the counts and each row's
  best.

**Band boards (`--backtrack_unlock_right H[,R]`, H = 2..13).** The search above
stops at the right edge, which has to chain at the end of every row: that is
what makes its tree die out. With this flag the board becomes a **block** and
everything outside it is the **band**, for the dives or the tail tools (the
backtracker's `--holes ... --order frontier`, the ender). With `W = 15-H` and
the **unlock row** R, the block is rows `0..R-1` whole and rows `R..S` x columns
`0..W`:

- R defaults to N+1, the first searched row, so no piece the beam placed is
  given back and the band is the top-right `H` columns from row N+1 plus the
  rows above S (`3,8` from `--backtrack_row 7` at stop row 12: the top-right
  quadrant). R = 0 is the band of earlier versions: every row gives back its
  right H columns, the bottom row's too (its BR corner included). An R above S
  gives nothing back and turns the flag off (a `[cfg]` note says so).
- The beam is unchanged through row N. When R <= N each root then gives back
  columns W+1..15 of its rows R..N: their inner pieces and right edges return
  to the pool. The root is rebuilt from the bare border, rows below R whole and
  the others over columns 1..W. The tops under the band stay owed, so do the
  column-W right faces and the edges given back, and colour parity (5.6)
  applies as it is.
- Rows N+1..S are searched exhaustively: whole below R, over columns 1..W from
  R on, a row closing at column W.
- When R <= N, roots that differed only in the columns given back are the same
  board. The first of each, in rank order, is kept (`root_repeats` in the log)
  before the roots are selected, so the search still gets M x width distinct
  roots.
- `--incomplete_top` writes one-break stop rows as without the flag, the break
  anywhere on columns 1..W (above), and their layered extension may take one
  more break (5.10).
- Every stop-row board is grown by the layered extension (5.10), which replaces
  the column-major one. `--backtrack_min_col K` then counts the band columns a
  board may leave open: K = H, the default, writes every board with its
  longest extension; K < H writes only boards whose extension completes layers
  1..H-K, out to column 15-K and up to row S+H-K. K = 0 asks for every layer,
  which is the whole board when S + H >= 15, so it writes almost nothing. Without `--end_dive`, a given `--emit_score S`
  also drops boards whose extended board matches fewer than S edges. Both are
  checked before a board is buffered, so the boards that miss them never
  reach the disk.
- **Written** (5.8): the block, the extension's prefix and the band corner
  clues. The configuration's frame outside the block (the right column from
  row R, the left column above the block with the TL corner; under R = 0 also
  the rest of the bottom row with the BR corner) and the TR corner are given
  back: the extension may place any edge on any side and any corner on any
  open corner cell.
- **Clues.** `--clue_corners` needs `--backtrack_row` 2 or more when H >= 3 and
  R <= 2. Every corner clue whose cell is in the band goes home: (2,13) when
  R <= 2, whose left neighbour comes from the beam, and (13,2) and (13,13)
  above a lower stop row or (13,13) in the band.
  The search also pins the row-13 clues, which the beam's pin schedule leaves
  out: at stop row 13 one in the block is placed on its cell, a block cell
  right under a clue shows its bottom colour, and a block cell right left of
  a band clue (13,12 when R = 3) shows its left colour. So a clue on the board
  never breaks against the block (the tail's `--breaks 0` drops a board with
  a break among its kept pieces). `--clue_center` needs every enabled centre
  cell inside the block.
- **Refused:** `--lambda_corners` (its corner blocks are built on the frame the
  band gives back), `--free_top_clue` and a nonzero `--cap_top` (both act in
  the column-major extension). `--exhaust_border_color` and `--BR` still shape
  the sampled border, but its band part is not written. `--lambda_reserve` acts
  in the beam only; its tally counts the pieces given back as free.
- **Size.** Without the right edge the tree no longer dies out. Measured on
  border row 0 of `data/borders_annealed_fix12.csv` (width 2000, 2
  configurations, H = 3, R = 0), from `--backtrack_row 8`:

  | stop row | roots | row-S boards | written (near twins dropped) | extension |
  |---|---|---|---|---|
  | 12 | 12,419 | 148,815 | 98,679 | mean 6.2 cells, max 25; no whole layer |
  | 10 | 12,559 | 2.4 M | 1.44 M (2.8 GB) | mean 18.1 cells, max 60; 0.14 layers |

  From `--backtrack_row 7` (one configuration, stop row 12, 54 s on 4 threads)
  the search made 6.3 G nodes and 13.0 M row-12 boards, 1,241 per root; 8.5 M
  were extended after the near twins, and `--emit_score 365` wrote the 60 that
  completed layer 1 (best 379, 35 band cells) instead of 17 GB.

  With the default R the band is narrower and the tree smaller. Random borders,
  width 10000, 6 configurations, `3,8` from `--backtrack_row 7` to stop row 12,
  `--extend_nodes 0`, 4 threads: ~9 s a configuration, 20,000 roots, ~5,100
  row-12 boards and ~67,000 one-break stop rows a configuration.

  A root's boards are held in memory until the root is written. Use a high
  `--backtrack_row`, `--backtrack_min_col`, `--emit_score` or `--max_emitted`
  (checked after each root) to bound a run, and a separate `--out_dir` per
  H,R: runs with different H or R append to the same `beam_completions_*`
  file.

**Used-up inner colours (`--exhaust_inner_color N`, N = 1..8).** The
inner-colour counterpart of `--exhaust_border_color` (5.3), in the spirit of
Blackwood's solver: choose a few colours and use them up early, so the last rows
have fewer colours to match. Here "used up" is complete: by the stop row S no
inner piece and no edge piece still carries a marked colour, so nothing above
S -- the extension, the dives, the top border -- ever sees it. N (usually 1 or
2) colours are marked per configuration from its border, the beam is pushed
toward them, and every board is held to the rule.

- **Marking, from the border.** Of the 56 edge pieces, n_c show inner colour c
  inward (seed_Edge5: 1 to 6 each, printed at startup). A border's deficit
  `d_c = n_c - k_c` counts the c edges that are neither on the bottom row
  (cols 1..14) nor on the left column at or below S: they are left for the
  right column, which the beam fills up to S, so it is what the beam still has
  to place there. A colour is eligible with at least 3 edges (1 or 2 are fully
  committed by chance too often), at most k on the left column above S (k the
  stop-row tolerance below; all marked colours together at most k, each such
  edge spends one of the k faces), none on the
  fixed top border (rotations mode) and none on a clue piece above S. The N
  eligible colours whose commitment `k_c = n_c - d_c` is least likely by
  chance are marked: smallest `p_c = P(K >= k_c)`, K hypergeometric (56 edge
  pieces, n_c of colour c, the 14 + S on the bottom row and left column
  drawn). Ranking by p, not by the raw deficit, keeps colours with many edges
  in play: at S = 11, 6 of 6 has p 0.006, 5 of 5 0.014, 4 of 4 0.034, 5 of 6
  0.056, 3 of 3 0.083, 4 of 5 0.117, whereas the deficit alone let colours
  with 3 edges take nearly every mark. Ties go by a hash of the master seed,
  the configuration and the colour, so a run rotates through them. `D_N`, the
  sum of the marked deficits, is what the right column must still take.
- **Choosing the border** (`--random_edges`). Each bottom is drawn exactly as
  without the flag (best of 32 walks under `--tau_bottoms`, or the
  `--exhaust_border_color` bottom), so it is never overloaded with a colour.
  For each left column the run needs, K = (N+1)^3 ordinary left columns
  (2 (N+1)^3 with `--exhaust_border_color`, whose lefts vary less) are
  drawn (each the best of 32 walks under `--tau_columns`, repeats and row-1
  failures skipped as usual) and the one with the smallest sum of the marked
  colours' log p is kept, the
  first drawn on ties. The walks are unweighted, so the colours emerge from
  the sampling; every border is a fresh draw, and at tau 0 a seeded run
  repeats. A left draw costs about 0.16 ms (1.9 ms with
  `--exhaust_border_color`). Measured on 300 bottoms (D_N = 0 share, one left
  / best of K):

  | N | plain: K | plain | `--exhaust_border_color`: K | `--exhaust_border_color` |
  |---|---|---|---|---|
  | 1 | 8 | 45% / 98% | 16 | 53% / 84% |
  | 2 | 27 | 9% / 76% | 54 | 7% / 44% |
  | 3 | 64 | 1% / 25% | 128 | 0% / 2% |
  | 4 | 125 | 0% / 2% | 250 | 0% / 0% |

  Almost every other border leaves one or two edges, which the beam places in
  the right column (the bias below rewards it). At tau 0, 50 borders drawn
  this way were 50 distinct and marked 11 different colours. Rotations mode
  only marks.
- **The rules** (exact; k the stop-row tolerance below, default 4N). At every
  row r < S a board is dropped when
  - *edge fit:* the unplaced marked edges, all marked colours together, exceed
    the right-column cells r+1..S plus k minus the marked edges on the left
    column above S (an edge has one inner face, so edges of different marked
    colours compete for the same cells; each edge left above S owes one demand
    of its colour, one of the k faces);
  - *carriers:* the unplaced inner pieces carrying any marked colour exceed
    the 14 (S - r) inner cells of rows r+1..S, plus k. This fires mid-beam for
    N = 2, long before the residual checkpoint.

  At the stop row a board is kept only if at most k marked faces are left,
  summed over the colours (`total_c - consumed_c`). Right after colour parity
  (5.6) with exact demands `R_c >= D_c`, and every marked edge still above S
  owes a demand, so this one check also leaves at most k marked edges above S:
  the edge rules are exact for any k. With k = 0, `R_c = 0` forces `D_c = 0`:
  no edge, no left interface above S and no top of row S shows the colour.
- **The stop-row tolerance** (`--exhaust_check S:k`, at most 32, default
  `S:4N`; `S:0` is the exact rule): up to k marked faces may stay above S,
  edges included. Measured with N = 2, S = 11, width 1000, 12
  configurations: `S:0` gives no board, `S:4` 31 boards from 3 configurations. `[sum] exhaust_inner_color`
  then counts the stop-row boards by faces left, 0..k. The default was `S:2N`
  until long runs showed the limit binding: with N = 2 at `S:3`, 91% of the
  stop-row boards had exactly 3 faces left and each face of tolerance gave
  about 10x more of them, and 29 of 47 N = 1 boards that reached 464+ sat at
  the limit of 2. Unmarked boards leave about 14 faces of each inner colour
  above row 10, 3 to 10 of their scarcest.
- **The loose checkpoints** (`--exhaust_check ROW:TOL[,ROW:TOL]`, rows below S,
  default `S-1:6`; up to 16 entries with S:k) prune earlier, heuristically, on the residual
  `residual_c = R_c - F_c - Q_c = S_c + T_c - Q_c`: `R_c` the faces of c on
  unplaced inner pieces, `T_c` the frontier tops of c, `F_c = D_c - T_c` the
  demand the frame still owes (each frame face takes exactly one inner face, so
  an edge's own face is not counted: the factor is 1), `Q_c` the faces of c on
  clue pieces still to come. It is the colour's free supply, never rises, and
  colour parity keeps it at 0 or more.
- **Faces-left checkpoints** (`ROW:fK`, rows below S): at most K marked faces
  left after row ROW, summed over the colours, edges included -- the stop row's
  own count, earlier. It reads what the board has placed, where the residual
  reads what it still owes. Measured on `--blackwood` boards (S = 12, width
  15000, `--backtrack_row 5`, 52 borders, 40-50 min an arm): a cut at row 6
  alone on faces left (`6:f19`, 65% of the boards there) gave 67 distinct boards
  >= 462 an hour, the residual (`6:12`, 37%) 45, no cut 73, a floor on placed
  sides of c14, c22 and the frame colour (50%) 87. The residual drops the
  wrong boards; `--blackwood` uses faces left.
- **Defaults and `--exhaust_check` given.** Each mode has its default rows
  (`S-1:6,S:4N`; auto1 `8:10,S:4`; auto2 `8:14,S:13`; `--blackwood` a ramp of
  `ROW:fK`, below). An explicit `--exhaust_check` replaces all of them: a row
  it does not list gets no check, the stop row included (then nothing is
  required there, and the edge-fit and carrier rules, which follow from the
  stop-row tolerance, never fire); `--exhaust_check none` turns every check
  off and keeps the marks, the bias and the colour-first candidates.
  The beamer's `[cmd]` line always writes the checks the run used.
- **Calibrating.** `[sum] exhaust cuts by row` gives the boards each row tests,
  those each rule cuts and the share cut. Under `--verbose`, `[sum] exhaust
  marked faces left by row` and `[sum] exhaust residual ... by row` give
  p10/p25/p50/p75/p90 of both measures over the boards each row check sees
  (before it cuts): a threshold at the pXX cuts about 100 - XX% there. Rows
  that a run checks see the survivors of the rows below, so set a ramp from
  the bottom up, a short run per step.
- **The bias** (`--lambda_exhaust_inner F`, default 0.15; 0 = off). With
  `Phi_c(R) = sum_{r=R+1..T_c} min(4, T_c/r)` (T_c the colour's inner faces), a
  child earns `F * u_row * sum_c Phi_c(R_c)` over the marked colours, in the
  corner term's unit (5.12): each face placed is worth `min(4, T_c/R_c)`, more
  as the colour runs low, and the score is a state of the board, so boards
  with different pasts compare fairly. On the stop row the frontier tops count
  as not yet placed (a top there can never pass). A right edge of the colour
  counts through its joint, the column-14 piece's right face, so the bias also
  pulls the deficit edges into the right column early.
- **Colour-aware candidates.** The bias can only rank the children it is
  given, so with it on the beam also builds them colour-first (stable orders,
  ties keep the database's fan-out order):
  - *A records:* a parent's first 4 x quota records (per slice) are tried in
    order of the marked faces of their 5 pieces, so the parent's quota of
    children goes to the colour's chains first; the rest of the cell follows
    as usual (fan-out order, then a random tail);
  - *B and C chains:* the window takes its nB B chains and its nC C chains in
    order of their marked faces, from the first 32 conflict-free ones
    (`EXIN_LOOK`); a probe had found a skipped B with more marked faces in 49%
    of the window picks, a skipped C in 9%;
  - *closure:* the demand part of the closure term (5.6) leaves the marked
    colours out, so a marked colour running low while the frontier still
    shows it is no longer penalised.

  Without the flag nothing changes: the database order already is the plain
  beam's ranking, and there is no colour to sort by. `E555_EXIN_PROBE=1`
  turns the orderings off and prints the probe and the bonus spread by row.
- **Auto marks (`--exhaust_inner_color auto1` / `auto2`).** Instead of
  marking from the border, the run follows the colours the beam is already
  running low on.
  - The border is drawn as without the flag (one left column, no best of K)
    and nothing is marked, so rows 1..4 run as a plain beam.
  - After row 4 (a beam row: the beam must run past it, `--backtrack_row` or
    `--stop_row` above 4) every board votes for its N eligible colours with
    the fewest faces left on the inner pieces (eligible as above: the left
    column above S, a clue above S and a fixed top border rule colours out).
    The N most voted are marked; from row 5 the bias, the colour-first
    candidates and every rule act on them as on border marks.
  - Why row 4: on run B's boards (no marks) the colour a board had fewest
    faces of after row 4 ended among its 2 scarcest at the stop row in 56% of
    them (62% after row 5, 12% by chance), and within a configuration a median
    66% of the boards agree on it. With `--backtrack_row 6` it leaves rows 5-6
    for the bias.
  - The default checks are a soft residual check at row 8 (or S-1 when S is 9
    or less), `8:10` for auto1 and `8:14` for auto2, and a looser stop row
    than border marks for auto2: `S:4` for auto1 (as 4N), `S:13` for auto2,
    set so that 20-50% of the boards reaching the stop row pass. Measured with
    the stop row open (`S:32`; width 2000, `--backtrack_row 6 --stop_row 10`,
    about 12 configurations a seed, 2 under `--backtrack_unlock_right 4`), which
    understates the share a real tolerance passes (the carriers rule loosens
    with it): auto1 at 4 faces 17% (at `S:4` itself), 38%, 32% unlocked; at 5
    faces 50% to 59%. auto2 at 8 faces (4N) 1.7%, 12 faces 25%, 13 faces 36%
    (25% unlocked), 14 faces 49% (38%). At the defaults themselves (another
    seed): auto1 24% (37% unlocked), auto2 32% (53% unlocked, one
    configuration). `[sum] exhaust_inner_color` prints the share that passed,
    to set `--exhaust_check S:k` from.
    The 2-colour check tests the worse of the two colours, so it needs more
    room: on unmarked boards (run B; the random-edge boards of
    `data/best_463.csv`), 8:14 for the two colours voted passes the same share
    as 8:10 for one (84% and about 45%). Explicit `--exhaust_check` wins.
  - Not with `--blackwood` (fixed marks). Under `--backtrack_unlock_right` the
    vote and eligibility count the band's edges against `S:k` as border marks do.
    Unlocked runs find far more stop-row boards (hundreds of millions in two
    configurations at width 2000), and the looser auto stop row passes a
    quarter to a third of them: bound the dives with `--max_emitted` (or
    `--emit_score`). With millions of boards queued, the dives stop at
    `--time_limit` (5.11), and the boards they had not reached are not
    written.
  - The `[sweep]` line shows the marks and their vote shares
    (`auto=c13(70%),c21(44%)`), `--verbose` a `[beam] ... auto marks` line, and
    `[sum] exhaust_inner_color autoN` the configurations marked, the mean vote
    share and those left unmarked (dead by row 4, or no colour eligible).
- `[sum] exhaust_inner_color N` gives the marks, the D_N histogram of the
  borders run and the stop-row boards by marked faces left; `[sum] exhaust
  cuts by row` the boards tested and those cut by the edge fit, the carriers,
  the residual and the stop-row rule,
  and `[sum] exhaust_inner_color` the share of the boards tested at the stop row that pass;
  `[sum] exhaust residual by row` the surviving boards' mean marked residual.
  `E555_EXIN_MEASURE=K` prints the D_N table above for K bottoms and exits.
- **Measured** (12 `--random_edges` configurations, width 1000,
  `--backtrack_row 6 --stop_row 11 --end_dive 100`, one seed): N = 1 reached
  row 11 in 10 configurations with 146 stop-row boards, every one with its
  colour gone from all pieces; dives best 455, mean 451.6 over 70. The stop-row
  rule cut 99% of the boards reaching row 11, row 10's residual 10%, the edge
  fit nothing. N = 2 brought 3,370 boards to row 11 and none had both colours
  gone: it needs more breadth (configurations, width). Under the earlier,
  looser rule (used up but for faces the frame still owed, at S-1), the same
  borders gave: lambda 0, 1 configuration and 39 boards; lambda 0.15, 8 and
  163 (328 with the B ordering).

**Blackwood preset (`--blackwood`, needs `--random_edges`).** After Joshua
Blackwood's record solver (github.com/jblackwood345/EternityII_Solver, GPL-3.0;
only its published numbers are used here). His solver prioritises the colours
{13, 16, 10} of its own numbering (one frame colour, two inner ones) and, at
every depth of its row-by-row fill, cuts a branch whose placed pieces carry
fewer than a scheduled number of their sides (a ramp to 119 of 122 at depth
160). His piece list is E555's, in the same order, so the colour map is exact:
13 -> 5, 16 -> 22, 10 -> 14. He pins only the centre clue (piece 138 here, at
(7,7), the frame of `--pin_clue 1`). The preset keeps E555's search and uses
the `--exhaust_inner_color` machinery only:

- `--exhaust_inner_color 2` with the marks fixed to c14 and c22 (the left
  column is still the best of K by their p), `--exhaust_border_color` (its
  random frame colour plays his 13), `--stop_row 10`, `--backtrack_min_col 3`
  with `--backtrack_row`, `--no_top_dedup` (tops one piece apart can extend
  very differently), `--end_dive 5000 --end_polish 6000`, `--parent_cap 16`.
  Any of these given explicitly wins.
- **Default checks: a ramp of faces left** (`ROW:fK` on rows 2..S-1, the
  stop row its own count; printed in the `[cmd]` line and the `[cfg] blackwood`
  line). His floors do not transfer as they are: the beam and the row-wise
  search fill whole rows, and 0.95 of his values cut every configuration by
  row 6 (at row 6 the boards carry about 93 of the 122 sides, his floor asks
  102-108). The ramp counts his quantity without his frame colour, whose place
  `--exhaust_border_color` fixes low on the board anyway, and is set so that no
  row cuts more than about 90% of the boards reaching it:

  | row | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14+ |
  |---|---|---|---|---|---|---|---|---|---|---|---|---|---|
  | faces left at most | 66 | 49 | 36 | 26 | 18 | 14 | 13 | 11 | 9 | 7 | 5 | 4 | 3 |

  The stop row S allows 2 fewer than its column (at least 3): 7 at S = 10,
  so the default at S = 10 is `2:f66,3:f49,4:f36,5:f26,6:f18,7:f14,8:f13,9:f11,10:7`.
  Measured at S = 10 (width 10000, `--backtrack_row 6`, `--clue_center
  --pin_clue 3`, the preset's extension and min_col 3, 8 borders, 10 min): the
  share cut by row was 81, 87, 76, 75, 75 (beam rows 2-6: the children are
  plentiful, so the beam stays full of boards on the ramp), 56, 17, 33 and 74%
  at the stop row; every border reached row 10, 74 s a border, 5,345 boards
  written (dives 5000/6000), mean 458.3, best 463, 18 at 462. Two looser
  ramps gave 2 borders (237 s each, mean 454.6) and 4 (148 s, mean 457.6) in
  the same time. Rows 11-13 are extrapolated. For another search (say S = 12
  from `--backtrack_row 5` with `--incomplete_top`) set the checks explicitly:
  `--exhaust_check 6:f19` alone cut 65% at row 6 there. Under
  `--backtrack_unlock_right` the ramp holds on the beam rows only and the stop
  row keeps Blackwood's 3.
- **Clues.** Every clue frame puts a c22 piece on row 13 (254 or 180), so with
  `--clue_corners` one c22 face and its neighbour's stay above a stop row
  below 13: every row of the default ramp gets 2 more, and an explicit
  stop-row tolerance below what the clues keep is refused. The other clues sit
  below the stop row or carry neither colour. To follow Blackwood, add `--pin_clue 1` (centre clue only);
  any clue flag needs its own `--db_file`.
- A border whose best left column leaves c14 or c22 with more edges on the
  left column above the stop row than the stop-row tolerance can never pass:
  it is not run, and `[sum] exhaust_inner_color` counts it ("borders
  skipped").
- **Measured** (S = 12, width 15000, `--backtrack_row 5`, `--incomplete_top`,
  min_col 0, `--extend_nodes 0`, dives 20000/30000, 50 min an arm, one seed,
  no row checks): `--blackwood` gave 72 distinct boards >= 462 an hour
  against 53 for the same search without it (another border set; width 15000
  alone gave 56); ten times the bias (`--lambda_exhaust_inner 1.5`) did not
  help.

### 5.10 Column-major extension (`--extend_nodes`, `--backtrack_min_col`)

Under `--backtrack_row`, every board completing stop row S is continued before
it is written or dived: a second exhaustive, break-free search over rows
S+1..14, cols 1..14, in **column-major** order (column 1 bottom-up, then
column 2, ...). The board is written from the deepest prefix reached (the first
found at that depth, so thread-independent). Unfilled cells collect in the
top-right corner; the right column and the top border stay open.

Every cell is tested on its own: an unused piece fitting left and bottom; on
row 14, a top colour that an unplaced piece of the top-border pool still carries
(a counter per colour: the rotations row's top border, or all unused edges under
`--free_edges`); next to a clue cell, the clue's facing colour, and the clue
itself on its cell when the orientation is known (the extension stops at a clue
cell of unknown orientation).

- `--extend_nodes N` caps placements per board (default 100000; 0 = off). The
  search is usually tiny: 1.61 M row-9 boards were extended in a 16.6 s run,
  mean 2.4 cells, max 32 of 70, cap never hit.
- `--backtrack_min_col K` writes only boards whose extension fills columns
  1..K whole (exact up to the node cap). It selects, from a low stop row, the
  boards that can grow whole columns without a break.
- Under `--random_edges` the sampled left column is not written above the stop
  row, so the extension chooses column 0 there itself: the sampled edges above
  S are released, and columns 0 and 1 are filled together row by row (a
  frame-left edge on the column-0 top below, then the inner piece beside it)
  before columns 2..14. An edge placed in column 0 leaves the top-border pool.
  "Whole columns" still count from column 1.
- `--cap_top [N]` (on by default; `0` = off) closes the top-left border
  inside the extension. The region visits (15,c) right after (14,c): the TL
  corner on (15,0) (the fixed one; under `--random_edges` either corner off
  the board, its bottom on column 0's row-14 top, visited after (14,0) and
  (14,1)), then a top edge on (15,c), unused, frame up, its inner colour the
  row-14 top below and its left frame colour its neighbour's right one (in
  rotations mode only the row's top edges, in their own spin). A prefix that
  ends on a row-14 cell (or on the corner) is never kept, so every filled
  row-14 cell is closed above and the top-left cannot break against the
  extension; a column that stops below row 14 still counts. Extensions can be
  shorter than with `--cap_top 0`, and "whole columns" (`--backtrack_min_col`,
  the extension lines) are the capped ones. The `top cap` figure of `[sum] extension` gives the row-15
  cells per board. The diver's `--cap_top` is still the older tie-break (9.2).

**One break in the extension** (`--incomplete_top` with `--backtrack_row`).
Some boards get a second pass of the extension:

- **Which boards.** Every one-break stop row (5.9) that passes the min_col cut. Perfect stop rows get it only under `--end_dive`, whose dives add breaks anyway.
- **The pass.**
  1. Keep the first pass's cells in columns ≤ K (with their cap cells, and column 0 under `--random_edges`).
  2. Search everything above them again, exhaustively, with a fresh `--extend_nodes` budget.
  3. Let one joint break at any depth at or past the first pass's deepest one.
- **Effect.** Every prefix that gets as far as the first pass tries every piece at the cell where it is stuck, then continues break-free above it. When the first pass was exhaustive, the break lands exactly on that frontier.
- **What may break:**
  - a left, bottom or clue-facing joint of an inner cell, or a clue placed with one joint off;
  - a cap edge's inner or frame joint, or the corner's bottom;
  - a column-0 edge's bottom, but only with K = 0, since column 0 is otherwise kept.
- **What stays.** The row-14 top-border test and the cap's spin rule still apply.
- **Result.** The deeper pass wins; on a tie, the first pass does. So the extension is never shorter, and a board that gains has exactly one break above the stop row.
- **Counts.** `[dfs]` reports `ext_breaks=`. `[sum]` reports how many written boards used the break.
- **Measured.** At width 5000, stop row 10, K = 3, on 4 threads, 136 k of 138 k one-break boards gained: mostly 2 to 4 cells, at most 13. The backtrack took 64 s instead of 50 s.

**The column check** (always on with `--backtrack_min_col K >= 1`). Most
stop-row boards are otherwise found only to fail the extension. A board can be
written only if its column 1 runs whole up to row 14, and the row-major search
fills every column of the rows up to S, so each time a row's column-1 piece is
placed (rows N+1..S), the search looks for one way to stack column 1 from the
next row to row 14, as the board will have to build it:

- each piece fits the left column's colour beside it and the top of the piece
  below; no piece is used twice, and none the board already holds (the pieces
  the extension may release, 5.7 and below, count as free);
- under `--random_edges`, column 0 above the stop row is chosen too, as the
  extension does: a frame-left edge on the column-0 top below, its inner colour
  the left colour of column 1; rows up to S keep the sampled column;
- row 14's top must be a colour the top-border pool still carries, the stack's
  column-0 edges taken out of the pool;
- the column-1 cell next to a clue cell the extension will fill shows the clue
  the colour it needs.

Nothing else is asked, so every board the extension would keep has such a
stack: **the written boards are exactly those written without the check**,
while fewer boards are found, sooner. At the stop row, each of columns 2..K
must also leave a top some available piece can sit on (a clue cell's colours
around it, a border colour on row 14).

The search keeps two caches. A state (row, column-0 top, column-1 top) that
failed with some pieces taken fails with any more taken, so a dead state is
stored with the pieces taken then and recognised whenever all of them are
taken again; a stack found is stored with its pieces and stands again while
none of them is taken and its row-14 top is still in the pool. Both are emptied
at the start of every job and at the hand-off rows, so no answer depends on the
thread count. A check past 50,000 steps answers "unknown" and cuts nothing.

Measured, `data/borders_annealed_fix12.csv` row 0, `--backtrack_row 6`,
`--no_top_dedup` (backtrack time, nodes, boards found at the stop row, boards
written); "no check" and "reuse" are the earlier builds' no-check run and a
check that let pieces repeat between rows:

| stop row, K, threads | check | backtrack s | nodes | found | written |
|---|---|---|---|---|---|
| 9, 5, 4 | none | 2.02 | 341 M | 1,170,357 | 55 |
| 9, 5, 4 | reuse | 1.26 | 151 M | 387,105 | 55 |
| 9, 5, 4 | **exact** | **1.15** | 140 M | 354,622 | 55 |
| 10, 5, 4 | none | 4.29 | 740 M | 34,570 | 0 |
| 10, 5, 4 | **exact** | **2.23** | 309 M | 7,390 | 0 |
| 10, 2, 1 (2 configurations) | none | 33.2 | 1504 M | 70,352 | 823 |
| 10, 2, 1 (2 configurations) | reuse | 20.2 | 699 M | 16,901 | 823 |
| 10, 2, 1 (2 configurations) | **exact** | **18.0** | 650 M | 15,603 | 823 |

The written boards were byte for byte the same in every row. Under
`--random_edges` (two bottoms, stop row 10, K = 2) the check cut little --
6,597 boards found instead of 6,649 without, the same 4,746 written -- because
a free column 0 above the stop row lets almost any column 1 reach row 14; its
cost there is small (0.34 s against 0.28 s). Earlier builds also tried wider
strips (columns 1..W, W up to 5): they cut more boards but cost more than they
saved, and building strip rows from the chain database's records was slower
still; re-testing a row before its right edge cost more than it cut.

Growing by columns keeps many more boards alive than growing whole rows (it
does not have to chain the right-edge pieces): above row 9, 140 of 1.23 M boards
completed columns 1-6 (30 cells) break-free without the row-14 test, against 3
that completed rows 10-11. With the row-14 test, 1 did: the top border is the
binding constraint.

The extension does not by itself improve dives. The same 3,265 row-10 boards
dived with `E555_diver --end_dive 2000 --end_polish 200`:

| dived from | mean | best | >= 455 | >= 456 |
|---|---|---|---|---|
| the stop row (`--extend_nodes 0`) | 452.36 | 458 | 217 | 58 |
| the extension (mean 1.6 cells) | 452.28 | 458 | 215 | 37 |

Use it with `--backtrack_min_col` for selection; use `--extend_nodes 0` when
every stop-row board is dived anyway.

**Layered extension** (under `--backtrack_unlock_right H,R`, 5.9). The
stop-row board is the block, rows 0..R-1 whole and rows R..S x columns 0..W
(W = 15-H); the extension grows the band around it in L-shaped layers along
one fixed path:

1. layer k goes up column W+k from row R to row min(S+k, 15);
2. then left along row S+k from column min(W+k-1, 15) to column 0;
3. then back to row R for layer k+1.

An arm past column or row 15 is left out, so the last layer of a square block
is the frame's right column and top row; a block lower than wide ends in
row-only layers. Band corner clues are on the board from the start and the
path steps over them.

- Every cell takes an unused piece that matches each placed neighbour: an
  inner piece inside, an edge with its grey side out on the frame, a corner
  with both grey sides out on a corner cell. Any edge may go on any side and
  any corner on any open corner cell. Going up, a cell knows its left and
  bottom; going left, its right and bottom (a second catalog index by right and
  bottom colour serves those); a layer's turning cell knows only its bottom.
- An exact DFS of at most `--extend_nodes` placements per board keeps the
  deepest prefix of the path, the first found at that depth: a prefix is a
  fixed set of cells with no break, so the deepest is also the best scoring,
  and the result does not depend on the thread count. It goes on past the
  layers `--backtrack_min_col` asks for, as far as it can; it never changes
  the block, whose alternatives are the search's own boards.
- **One break** (`--incomplete_top`), for one-break stop rows always and,
  under `--end_dive`, for every board, as in the column-major extension: when
  the first pass, break-free, reached depth d0 and completed the layers
  `--backtrack_min_col` asks for (p_K path cells), a second pass keeps those
  p_K cells, searches every cell after them again, exhaustively and with a
  fresh node budget, and lets one joint break at any depth >= d0: after its
  matched pieces such a cell may take any piece of its kind that misses
  exactly one of the faces around it, block, band, clue or frame (grey sides
  stay out). The deeper prefix wins, the first pass's on a tie; the break
  cell is counted in `[sum] one-break stop rows: ... with a break in the
  extension`.
- The column check and `--cap_top` do not apply. The near-duplicate filter
  compares all of columns 1..W of the stop row.
- `--end_dive`/`--end_polish` start from the extended board, with free edge
  sides (the band's frame is no longer dealt by the rotations file).
- The summary reports cells and whole layers (`[sum] extension: mean ...
  layers`, the layered line under `--verbose`) and `[sum] unlock_right`:
  roots searched, repeats dropped, boards short of the asked layers or under
  `--emit_score`.

On the measured runs of 5.9 the band's first layer is the hard part: its
column-W+1 arm needs a piece per row that fits the block on its left and the
cell below, from the 52 inner pieces a 13 x 13 block leaves. From stop row 12
none of 98,679 boards completed it from `--backtrack_row 8`, and 60 of 8.5 M
from row 7; from stop row 10 (76 pieces left) 13% did, and the longest
extensions reached 60 cells, two whole layers.

**Sideburns (`--sideburns K[,F]`).** An alternative to the column-major
extension. Every stop-row board gets its first and last K columns completed
up to row 15 (or row T, `--sideburns_top T`), and the open centre of the top
rows (rows S+1..15 x columns K..15-K) is left for the dives. S = 11, `--backtrack_row 6`, K = 4, F = 6:

```
row 15   u  u  u  u  .  .  .  .  .  .  .  .  u  u  u  u     u  upper windows, rows S+1..15: filled
row 12   u  u  u  u  .  .  .  .  .  .  .  .  u  u  u  u     .  open centre: left for the dives
row 11   m  m  m  m  c  c  c  c  c  c  c  c  m  m  m  m     m  band rows F+1..S: kept as the
row  7   m  m  m  m  c  c  c  c  c  c  c  c  m  m  m  m        backtracker built them
row  6   l  l  l  l  c  c  c  c  c  c  c  c  l  l  l  l     l  lower windows, rows 0..F: re-tiled,
row  0   l  l  l  l  c  c  c  c  c  c  c  c  l  l  l  l        corners and frame edges included
                                                             c  core: never moves
```

- **K** (2..7) is the band width, counted from the frame: the left band is
  columns 0..K-1, the right band 16-K..15. K = 4 gives 0..3 and 12..15.
- **F** (-1..N, default N, the backtrack row) is the top of the lower
  windows: band rows 0..F are re-tiled. -1 re-tiles nothing.
- **The pool** is one for both bands: every piece off the stop-row board and
  every piece on a window cell. A piece freed from one band may end up in the
  other. Any edge may take any frame cell of the bands and any corner any
  corner cell, in rotations mode too; under `--end_dive` the dives then treat
  the frame as free. Clue cells keep their clue (the band is built around
  them), and corners pinned with `--BL..--TR` take only their piece.
- **Lower windows** are re-tiled exactly: the frame, the core beside them and
  the kept band row F+1 above them are fixed. A re-tiling mostly swaps a
  piece, an edge or a corner above all (5 frame colours against 17 inner
  ones), for an unplaced one with the same colours, which frees it for the
  top. The band rows F+1..S are not touched: each of their re-tilings is a
  stop-row board of its own, searched on its own.
- **Near twins.** The top-row near-duplicate filter (5.9) drops a stop-row
  board whose stop row has the same band cells as an earlier board of the
  configuration, searched with or without tickets, and differs from it in at
  most one centre cell. A board with a new band piece is always searched.
  The earlier boards sit in a lossy 32 MB table shared by the threads (one key
  per centre cell left out), so old boards fade out and the boards dropped
  depend on the thread timing. `--no_top_dedup` turns it off. On one
  configuration (`--exhaust_border_color --stop_row 10 --sideburns 3`, 4
  threads) it dropped 24% of the stop-row boards, 19% of the tickets (51,215 to
  41,292) and 29% of the configuration's time; `E555_diver --solid 1000` then
  gave 21% fewer fills of 246+ (883 to 697), about as many per minute (225 to
  227). Keeping only boards that wrote tickets dropped 1% of the boards and
  16% of the tickets.
- **Forced holes (`--solid_wall_holes N`, default 3; 0 = off).** Under
  `--solid`, a ticket is cut before the solid search when the walls of its
  open cells force N or more holes: open inner cells that no leftover inner
  piece can fill against their placed neighbours (a maximum matching), plus
  the open frame cells that the leftover edges cannot fill in a matched run
  (a DP over the edges left). On 11,603 tickets of one configuration, each
  given the whole solid chain, 3% reached 246 pieces: 5.9% of those with no
  forced hole, 3.3% with 1, 1.8% with 2, 0.3% with 3 or more. Cutting 3 or
  more drops 8% of the tickets and 1% of the fills of 246+; the bound costs
  about 0.15 ms a ticket, a solid search of 1,000 refills about 13.
- **Fillable boards only (`--keep_fillable [B[,T]]`, default off).** Spends the
  time on the boards and tickets whose open hole looks most fillable; its own
  section follows the sideburns.
- **Upper windows** are filled row by row, each row from the centre outward.
  A memo cuts a row whose tops could not be filled up to row 15 (or T) even
  if pieces could repeat; the same test, on the whole pool, drops a board
  before anything else ("dropped at once" in the log). The upper search takes
  only the lower pieces some re-tiling gives up.
- **Pairing.** The four windows are searched on their own. A band solution is
  a lower re-tiling plus an upper filling with no piece in common, a ticket a
  left plus a right solution with no piece in common, so no piece is used
  twice. A board whose two bands cannot both be completed writes nothing.
- **Tickets.** A ticket leaves a centre problem: the open cells, the colours
  the stop row and the bands show them, and the pieces left over. Each
  distinct one is written once per configuration (its hash is the board's
  dedup key), with no cap; a memory ceiling of 65,536 tickets per stop-row
  board is reported if it is ever hit. Rows keep the beamer's ids.
- **Open top (`--sideburns_top T`, default 15).** The bands are filled only up
  to row T (above the stop row); their cells above T are emptied, any piece
  there goes to the pool, and they are left for the dives with the centre.
  T = 14 leaves row 15 and its two corners open: the row where nearly every
  band dies, since all its cells are frame pieces matching an inner colour
  below and a frame colour beside. The centre problem then also holds the
  colours the bands' row T shows the open rows above it. A clue cell above T
  keeps its clue.
- **Partial tops (`--incomplete_top`).** The tickets still go to row 15, and
  T (default 14) becomes the partials' row: the upper windows are searched to
  row T and each filling is then carried on to row 15. A board with a ticket
  to row 15 writes those; one without writes its tickets to row T to
  `_partial.csv` (kind `top` in `[sum] partials:`, dived as their own batch
  under `--end_dive`). No one-break stop rows are searched.
- **Budget and determinism.** `--extend_nodes` bounds the candidates one board
  tries (default 10,000,000 under the flag), shared evenly by its four window
  searches so one too big to enumerate cannot starve the others. The right
  upper window skips the pieces every left solution holds. Order is fixed, so
  without the near-twin filter (`--no_top_dedup`) any thread count writes the
  same file.
- Refused with `--backtrack_min_col`, `--cap_top`, `--free_top_clue`,
  `--backtrack_unlock_right`, `--center_block` and `--lambda_corners`.
- `[sum] sideburns K,F:` (`K,F to row T:` under `--sideburns_top`) gives the stop-row boards, those dropped at once
  (by band), the bands completed (left, right, both), the lower re-tilings
  and pieces released per board, tickets found and written (under `--solid`
  also the tickets by forced holes, 0/1/2/3+, and those cut), and the time; a
  second line gives, per band, how many boards' upper windows reached each
  row. `--verbose` adds `sb_both=` and `sb_tickets=` to `[dfs]`.

Measured on one `--random_edges` configuration (width 10,000,
`--backtrack_row 6`, stop row 11, 37,467 stop-row boards, 4 threads, 48 s of
backtrack). The search costs well under a millisecond per board:

| K, F | dropped at once | both bands | tickets | sideburns time (threads) |
|---|---|---|---|---|
| 2, -1 | 21,965 | 10,012 | 10,671 | 1.2 s |
| 2, 6 | 605 | 10,552 | 10,929 | 2.2 s |
| 3, -1 | 36,851 | 47 | 4 | 0.6 s |
| 3, 6 | 2,176 | 76 | 4 | 3.3 s |
| 4, 6 | 2,720 | 0 | 0 | 17 s |
| 3, 6, `--sideburns_top 14` | 1,778 | 4,954 | 29,061 | 3.5 s |
| 4, 6, `--sideburns_top 14` | 2,295 | 332 | 175 | 23 s |

- The lower rows matter most for the quick test: with F = -1 the top usually
  lacks a corner and edges whose frame colours can close it, even with pieces
  repeating. But exact re-tilings of the lower windows rarely release more
  than a piece or two, so the tickets grow little (+2.4% at K = 2).
- At K = 3 most boards with both bands complete use the same top corner or
  edge on both sides: 76 boards, 4 tickets. At K = 4 each band completes on
  about 1 board in 800 here (left 42, right 49) and this one configuration
  gave no board with both. An 11 h, 20-thread run over 1,862 configurations
  (K,F = 4,5, `--backtrack_row 5`, `--clue_center`) found 19.7 M stop-row
  boards: left 29,467, right 28,787, both 137, tickets 0. A band rarely has
  more than one to three solutions, and the two bands draw on the same 20
  off-board edges and 2 corners: at K = 3 only 2 of 59 boards with both bands
  had a left and a right solution sharing no piece (a piece every solution
  of both bands needs: an edge on 42 of them, an inner piece on 37, a corner
  on 22). Row 15 is the hard row: the frame colours alone always close; and
  no row-12 board was found over 37,467 row-11 boards. On the same
  configuration `--backtrack_min_col 1` (columns 0..1 of the left side only)
  wrote 18,958 of 34,010 boards.
- Leaving row 15 open (`--sideburns_top 14`) turns K = 4 from nothing into a
  ticket per 214 stop-row boards here: rows 12..14 of a band fill on about
  1 board in 12 (left 3,141, right 3,171), against 1 in 800 to row 15.
- A prototype that re-tiled each band as one strip from row 0 to row 15
  (backtracked rows included) completed each band alone on nearly every
  board at K = 4 but still gave no ticket, at 0.3 s a board.
- With `--clue_center --clue_corners` (rotations file, stop row 10, 147
  boards) K = 2 wrote 58 tickets and K = 3 none: the row-13 clues sit in the
  bands. An independent brute force over the raw stop-row boards found
  exactly the same centre problems in every tested case (K = 2..3, F = 1..7,
  with and without clues, `--sideburns_top` 13..15).

**Keeping the fillable boards (`--keep_fillable [B[,T]]`, default off).** It
works with `--sideburns`, for which it was made and measured, with the
column-major extension and with `--center_block` (both below). Most stop-row
boards and most tickets of `--sideburns` can never be filled well, yet
each costs as much time as a good one. The filter scores how fillable the open
hole of each looks, in microseconds, and spends the time on the best only. It
acts twice per border configuration:

```
stop-row boards --[best B%]--> bands completed --> tickets --[best T%]--> solid search --> fills
```

- **B**, the boards: only the best B% get their two bands completed. The
  cut-off comes from a first pass over every fourth root (about 0.3% of the
  time); a board under it is dropped before the near-twin table.
- **T**, the tickets (a board with both bands filled, only the centre open):
  only the best T% of those the kept boards gave get the `--solid` search. They
  are ranked together when the configuration's search ends.

Both are percentages kept: lower is stricter, 100 switches that filter off. A
bare `--keep_fillable` is `50,30`; B alone (`--keep_fillable 50`) keeps every
ticket. Not given, nothing is counted and nothing dropped. The scores rank
within one configuration only, so there is no threshold to tune per border, and
the choice does not depend on the thread count.

*The equation.* Cut every inner piece left over into its 4 faces and deal the
faces at random onto the face slots of the hole. How many deals match every
joint? For each inner colour c let

- R = the faces of colour c on the inner pieces left;
- W = the faces of colour c the hole's walls ask for: the placed faces around
  it, and the inner faces of the edges left, which will line the open frame.

W of the R faces go to the walls, and the other R - W must meet each other in
(R-W)/2 joints inside the hole. With J joints inside in all, there are
J! / prod ((R-W)/2)! ways to give the joints their colours, then R! ways to lay
each colour's faces on its slots:

```
matching deals = J! x prod over c of  R! / ((R-W)/2)!
score          = sum over c of  [ ln R! - ln((R-W)/2)! ]
```

J and the number of all deals depend on the shape of the hole alone, the same
for every board of one stop row (and for every ticket of the sideburns), so they
cancel in a ranking and the score leaves them out. One more point of score is e = 2.7 times
as many matching deals. The score is high when

- the faces left are bunched in few colours: 30 + 10 faces of two colours have
  14 times the deals of 20 + 20;
- the walls ask for colours there are plenty of: with 30 + 10 faces, six wall
  faces of the common colour leave 45 times the deals of six of the rare one.

The count is exact for free faces, but real faces are tied four to a piece, so
it ranks boards and does not estimate their number of fills. The sideburns
have fixed more of the hole by the time a ticket is scored, so its score adds
two terms that do look at whole pieces, their weights fitted on a run left out
of the results below:

- 1.25 ln(n + 0.3) for each open inner cell with two or more known sides, n the
  leftover pieces that fit it (a corner nothing fits costs the most);
- 1.4 ln n! per frame colour, n the joints of that colour the edges left can
  make along the open run of row 15.

*Results.* 26 borders over 12 bottoms (`--stop_row 10 --sideburns 3 --solid 500
--solid_min 246`; every fill then dived, walked and, from 247 pieces, reflowed;
95% ranges over bottoms and borders):

| | off | `50,30` | `30,30` |
|---|---|---|---|
| beam time per border | 274 s | 121 s | 89 s |
| 246+ / 247+ fills kept | 100% | 58% / 76% | 50% / 67% |
| boards >= 462 / >= 463 / >= 464 | 1351 / 106 / 8 | 1090 / 89 / 8 | 998 / 79 / 7 |
| >= 462 an hour, beam + finish | 453 | 724, x1.60 [1.52-1.67] | 836, x1.84 [1.74-1.94] |
| >= 463 an hour, beam + finish | 36 | 59, x1.66 [1.40-1.88] | 66, x1.86 [1.51-2.26] |

Both won on all 26 borders. Each filter also gains alone (>= 462 an hour on 8 of
the bottoms: `50,100` x1.22, `100,30` x1.37), and `20,20` was no better than
`30,30` beyond the noise. No setting made a 465 or a 249, so the effect on those
is not known; other stop rows and band widths are not measured.

*When to use it.*

- **A loop that keeps drawing new borders until the time is up** (`--samples 0`,
  the Slurm array): yes. The good boards lost on one border are more than made
  up on the next ones. `50,30`, the array's setting (`KEEP_FILLABLE`), is the
  gentler start; `30,30` gave x1.15 [1.10-1.22] as many >= 462 an hour as it,
  but on >= 463 the lead is not clear (x1.12 [0.97-1.29]). Finish every fill, as
  the array does: they come so much faster that this took about 0.73 (`50,30`)
  or 0.85 (`30,30`) of the beam time here, 0.5 without the filter, so the last
  round's beam should get about half of the time left. A finish held to 1/4 of
  the beam time loses most of the gain (`30,30`: x1.25 on >= 462, best fills
  first).
- **A few borders, with time to spare for each**: bare (`50,30`), or gentler.
- **A fixed set of borders searched to the end**, where every good board counts
  more than the time: leave it off, there it only saves time and loses boards.
- **With `--exhaust_inner_color`**: pick the filter alone. Using a colour up
  raises the same score, and adding it gained nothing (10 borders, >= 462 an
  hour against neither: `30,30` x1.75, with `auto1` x1.56, with `auto2` x1.66).

*With the extension and the centre block.* B is the same: it scores the stop
row, and the boards kept get their extension or their block. T ranks the
extended boards, or the complete blocks. The extension stops at a different cell
on every board, and a bigger hole has more matching deals whatever its colours,
so the plain score keeps the boards that got the least far. There each open cell
costs 8 points (sideburns scores are unchanged; every complete block of a run
leaves the same cells open, so there it moves nothing). Fills of 246+ kept when T
searches the best 30% of the boards of one run (`--solid 500`, 4 threads):

| | boards searched | plain score | 8 a cell |
|---|---|---|---|
| extension, 28 borders | 196,065 | 21% | 73% |
| `--center_block 6`, 17 borders | 8,585 | 67% | 67% |

The 8 was fitted on the extension's run (6 to 12 do about as well). On 20 new
borders over 4 bottoms, the default chain (`--solid 500 --end_dive`, width 3000,
factor 10; rows at 460+ edges, 95% ranges over borders):

| | off | `100,30` | `50,50` |
|---|---|---|---|
| time | 405 s | 228 s | 239 s |
| 246+ fills / boards >= 460 | 512 / 449 | 344 / 312 | 345 / 305 |
| >= 460 an hour | 3987 | 4926, x1.24 [1.13-1.34] | 4592, x1.15 [1.08-1.21] |

- **Extension**: `100,30` for a loop over new borders. T does the work: the
  extension is cheap, so B saves little and its first pass costs more than under
  the sideburns. Too few boards reached 462 to compare.
- **`--center_block`**: complete blocks are rare and the solid search took 7% of
  the time with C = 6 at `--solid 500`, so there is little to save unless the
  solid budget is large. Not timed.

It needs the backtracker, and T needs `--solid`; it is refused with
`--sideburns_top`, `--incomplete_top` (its partials are not ranked),
`--backtrack_unlock_right` and `--emit_hinges`. `[sum] keep_fillable B,T:` gives
the boards kept and the tickets, extended boards or blocks searched.

**Centre block (`--center_block C[,R]`).** The opposite of the sideburns:
every stop-row board gets the block of its C centre columns filled above the
stop row up to row 15, and the two squares beside it, the top corners among
them, are left for the dives or the tail. The block is columns
8-ceil(C/2)..7+floor(C/2): C = 8 is columns 4..11, and from stop row 11 it
leaves two 4 x 4 squares (32 cells).

- **Search.** Exact, from the pieces off the board: rows S+1..15 bottom-up,
  each left to right, an inner piece inside and a top edge, frame up, on row
  15 (in rotations mode only an edge the configuration dealt to the top, in
  its spin); every joint matched. A clue cell in the block keeps its clue.
  The frame is not re-dealt. A board costs a few microseconds.
- **Output.** Each complete block leaves an open problem (the pieces left, the
  colours around the open cells); each distinct one is written once. Under
  `--incomplete_top` a board without a complete block is written to
  `_partial.csv` (kind `top`) at its longest run, the deepest prefix of that
  order (the first found), if the run completes the rows up to R (default 13).
- **Budget and determinism.** `--extend_nodes` per board (default
  10,000,000); order is fixed, so any thread count writes the same file. The
  near-duplicate filter is off. Refused with `--backtrack_min_col`,
  `--cap_top`, `--free_top_clue`, `--backtrack_unlock_right` and
  `--sideburns`.
- `[sum] center_block C` gives the stop-row boards, the longest run's mean,
  how many blocks filled up to each row, the complete blocks and the
  partials; `--verbose` adds `cb_full=`, `cb_blocks=` and `top_partials=` to
  `[dfs]`.

Measured on the 12 configurations of one `--random_edges` run (width 5,000,
`--backtrack_row 5`, `--clue_center`, 4 threads): boards whose longest run
places at least N pieces (192 + run from stop row 11, 176 + run from 10).

| stop row, C | stop-row boards | time | >= 208 | >= 212 | >= 214 | 216 | best |
|---|---|---|---|---|---|---|---|
| 11, 6 | 126,531 | 12 min | 1,351 | 87 | 4 | 0 | 214 |
| 11, 7 | | | 645 | 29 | 14 | 3 | 216 |
| 11, 8 | | | 105 | 20 | 1 | 0 | 214 |
| 10, 8 | 73.5 M | 14 min | 16,613 | 469 | 18 | 2 | 216 |
| 10, 9 | | | 12,312 | 209 | 63 | 4 | 216 |
| 10, 10 | | | 5,898 | 130 | 13 | 1 | 217 |

- From stop row 11 the 8-wide block fills its row 12 on 4.9% of the boards,
  row 13 on 0.08% and row 14 on none; every cell of it is inner, matched on
  two sides among 17 colours, from the 42 inner pieces left. A band cell next
  to the frame matches among 5 frame colours: on the same boards
  `--sideburns 4,5 --sideburns_top 14` places 216 pieces on 166 boards.
- Stop row 10 gives 580 times the stop-row boards in about the same time
  (row 11 is where the backtracker's tree dies), and an 8-wide block over
  rows 11..14 (32 cells, 56 inner pieces left) fills on 1 board in 4,400.
  There `--center_block 8,14` writes ~16,500 partials of 208..215 pieces;
  R = 13 would write 794,000. The block's search takes about a tenth of the run.
- Complete blocks (the main file), on the same boards: from stop row 10,
  C = 6 on 45,209 (206 pieces), C = 7 on 384 (211; 620 written in 12 min)
  and C = 8 on 2 (216); from stop row 11, C = 5 on 20 (212) and C = 6..8 on
  none. Row 15 is the bottleneck: it takes C top edges in a row from the 22
  left, and only 7 of the 85,518 boards whose 8-wide block filled rows
  11..14 found them. Over 60 configurations of two seeds (about a minute
  each on 4 threads), stop row 10 with C = 8 wrote 11 blocks on 7 boards;
  stop row 11 with C = 6 wrote none (629,000 stop-row boards).
- An independent brute force over the raw stop-row boards found the same
  complete blocks and longest runs (stop row 11, C = 4 and 8).

### 5.11 Finishing boards: end dives and polish (`--end_dive`, `--end_polish`)

With `--end_dive M` every stop-row board is completed to 256 pieces, allowing
broken edges, and the best completion is written instead. The engine,
`src/C_tail/E555_dive.{c,h}`, is shared with the finalizer and `E555_diver`.

**A dive** fills the open cell with the fewest exact fits first; it places an
exact fit where one exists, and otherwise a placement from the smallest break
class, only when every open cell is stuck. Within a class it takes the
least-constraining value (fewest broken edges, then fewest stranded cells, then
most room left, up to 8 candidates played out), ties at random. A dive never
backtracks and cannot fail (piece-type counts always balance). Placed cells
never move. Edge pieces stay on the side their rotations row deals them, or any
side under `--free_edges`/`--random_edges`/`--backtrack_unlock_right`.

**Per configuration:**

1. **Stage 1**: M/10 + 20 dives per board.
2. **Stage 2**: boards whose stage-1 best is `>= S-4` (`S` = `--emit_score`,
   default 450), or the configuration's top 10% when that is fewer than 20%, get
   the remaining dives in 18 **cross-entropy rounds**. A weight `w(piece, cell)`
   steers only choices that would otherwise be random or ranked by room; after
   each round the top 5% of dives vote and
   `w += 0.3 log((votes + 1/2) / (expected + 1/2))`, clipped to +-2.
3. **Polish** (`--end_polish R`) improves dives that are already finished; it
   does not dive again. Stages 1 and 2 keep each board's 32 best distinct
   dives, not just the best one (`E555_diver --polish_top K`: K, with K/2
   walks). A board whose best dive is within 6 of `S` is
   polished; a board further below rarely reaches `S`. Only pieces placed by
   the dives move.
   - **Climb:** each of the 32 dives is hill-climbed: turn one piece or swap
     two, with frame-legal spins, while any such move adds an edge.
   - **Walks:** up to 16 of the best distinct climbed boards each start a walk,
     and the walks share `R` rounds. A round makes 4 swaps, each the least
     damaging of 16 random pairs with one piece at a broken edge, climbs again
     around the swapped cells, and accepts a board d edges worse with
     probability `exp(-d/T)`, T cooling 3 -> 0.3 over the walk. After each
     quarter the worse half of the walks moves to the better half's boards;
     each walk returns the best board it met.
   - The best board found replaces the board's best dive. `R = 0` runs the
     climb only.

Boards reaching `S` are written after each configuration, best first, duplicates
dropped, with the matched-edge count in field 2. `--max_emitted` caps the
written boards, and once it is reached the run ends after that configuration.

**Time.** Each dive batch of a configuration (the perfect boards, then the
one-break boards) gets `--time_limit` from its own start, within `--wall_time`.
So a configuration takes at most about three times `--time_limit`: the beam and
search, then each batch. The batch's boards are dived in queue order, 16 dives
between checks. The boards the deadline leaves without a dive are not written:
`[sweep]` shows `undived=N (time)`, and `[sum] boards:` gives the run's total. Without `--end_dive`, `--emit_score`
acts only under `--backtrack_unlock_right`, on the extended board (5.9).

**`--time_limit auto[,K]`** learns the limit from the run, so one setting fits
any thread count, CPU or settings.
- **Rule.** A configuration's beam and search get K (default 3) times an upper
  97.5% confidence bound of the median search: among the n sorted times, the
  u-th, u = ⌈n/2 + 0.98√n⌉. That rank is high while n is small (the maximum at
  n = 6) and nears the median as n grows. Configuration times are heavy-tailed,
  so no mean or deviation is used.
- **Start.** 600 s, or a tenth of `--wall_time` if more, for the first 6
  searches. It stays a ceiling unless K times the median exceeds it.
  The limit is never under 10 s, so short searches are never cut.
- **Samples.** The last 256 configurations that reached the search (beam
  deaths excluded). A cut one counts at its limit, so the limit cannot spiral
  down.
- **Dive batches.** Each kind learns its seconds per queued board, and a batch
  gets K times that bound times its boards, so a big batch is not cut for being
  big.
- **Log.** `[time_limit]` lines show the limit when it moves by more than
  ×1.5. A cut configuration's `[sweep]` line shows `(cap Ns)`, and `[sum]
  time_limit auto` gives the share cut and the time they used.

**Corner-seeded copies** (`--corner_seeds N`, default 4, with
`--lambda_corners`): a board with an alive top-corner block (5.12) is also dived
in up to N copies with such a block and a free pair of its top-border witnesses
fixed, so that corner is clean by construction.

Every dive's random stream is keyed by its board and index, and results merge
with order-independent keys, so the output does not depend on the thread count.
Work is split into jobs (32-dive blocks, learning rounds, polish candidates,
walks) on one queue, so a configuration with few boards still uses every thread.

Measured on 35 row-10 boards (border row 0 of `data/borders_annealed_fix12.csv`,
4 threads):

| setting | mean best | best | boards >= 452 | time |
|---|---|---|---|---|
| `--end_dive 2000` | 449.3 | 453 | 4 | 2 s |
| `--end_dive 10000` | 450.5 | 455 | 9 | 8 s |
| `--end_dive 50000` | 451.1 | 453 | 12 | 46 s |
| `--end_dive 10000 --end_polish 5000` | 454.6 | 457 | 35 | 17 s |
| `--end_dive 10000 --end_polish 20000` | 454.8 | 457 | 35 | 29 s |

Polish is the largest gain: `10000/20000` beat `50000` dives on all 35 boards
by 3.7 edges on average, in less time. Past ~10000 dives, spend time on polish
rounds.

### 5.11a Solid search, then dives (`--solid`, `--solid_min`)

`--solid [M]` ranks a configuration's boards by **solid pieces**, placed pieces
with no broken edge, and writes only the good ones. It works on every board the
run would write or dive: stop-row boards from the beam, the backtracker, the
column extension, `--center_block` or `--sideburns`, and with
`--incomplete_top` the partials too (their own file is not written). Each board,
in its configuration's batch:

1. **Lift.** Both pieces of every broken joint (a one-break stop row, a break the
   extension's second pass made) are lifted. A clue piece on its clue cell at its
   clue spin stays.
2. **Solid dives.** M dives (bare: 500, 5.13), M/10 + 20 then cross-entropy rounds as in
   5.11, where a cell with no exact fit stays empty instead of taking a break.
   Rank: pieces, then the hole bias `8 * (hole/piece joints) + each hole's
   distance to the frame` (the topper's and reflow's), smaller first.
3. **Walks.** The board's 4 best distinct dives each start a walk of M exact
   window refills (2x3 to 4x2 windows, mostly on a hole) over the open cells and
   the placed cells within 2 steps of them; a refill keeps the most pieces, the
   lowest bias of its first 4 equals. Stage 2 and the walks go to boards whose
   stage-1 best is at least `--solid_min` - 2 (stage 2 also to the top 10%, as
   in 5.11).
4. **Filter.** Fills with at least `--solid_min K` pieces (default 246; 245
   with `--end_dive`, 5.13) pass.
   Without `--end_dive` they are written, score = pieces, id tagged `_s<pieces>`.
5. **With `--end_dive`:** the passing fills are dived (their pieces stay; a bare
   `--end_dive` is 1000 dives here), then each dived board is walked over the
   whole board, clues in place aside, `--end_polish R` kicks (default 3000,
   0 = climb only), never worse (the walks of `E555_diver --local_search all`). The
   board is written at `--emit_score`, by edges, its id tagged `_s<pieces>`
   (the solid count before the dive).

One row per board, in the completions file. A configuration's solid batch takes
at most 262,144 boards (the dive engine holds ~2.3 KB a board); the rest are
dropped and counted (`[sweep] solid_dropped=N`). `--sideburns --incomplete_top`
can find millions of partials a configuration (2,000,000 in the first 24 s of
one, measured): without `--incomplete_top`, `--sideburns 3` hands on about 9,000
boards a configuration. The solid batch gets `--time_limit`,
the dive batch and the walk batch theirs. `[sweep]` adds `solid=best/passed`;
the summary adds solid lines (5.14). Raw or plainly dived boards come from
a run without `--solid`; `E555_diver --solid` runs the same chain on any file.

Measured on 43 centre-block partials (`--center_block 8`, 4 threads):

| setting | mean solid | time |
|---|---|---|
| solid dives 2000, no walks | 245.16 | 0.8 s |
| solid dives 100000, no walks | 245.30 | 21 s |
| `--solid 2000` | 245.86 | 1.3 s |
| `--solid 10000` | 246.07 | 5.3 s |
| `E555_reflow --time_limit 1` | 246.26 | 11 s |
| `E555_reflow --time_limit 5` | 246.56 | 55 s |

The same 43, by edges (best of each board):

| setting | mean | best | time |
|---|---|---|---|
| `--end_dive 10000` | 458.14 | 462 | |
| solid fills dived, no walk | 456.19 | 460 | |
| `--solid --end_dive` (3000 kicks) | 459.49 | 462 | 2.6 s |
| `--end_dive 10000`, then 3000 kicks over the whole board | 459.72 | | |

A solid fill dived without walks scores about 2 edges below plain dives: its
holes take the breaks the dives would have spread. The walk recovers all but
0.2, and the solid count ranks boards (r = 0.56 with the walked score; boards at
247 averaged 461).

### 5.12 Protecting the top corners and the reserve

**`--lambda_corners [F]`** (bare = 0.5; needs a rotations file and
`--stop_row <= 12`). The top corners are finished by later stages, and nothing
else protects the pieces they need. Per border row every legal filling of a
small block at each top corner is enumerated exactly (shared `tc_*` code in
`E555_database.c`); top-border cells `w` only witness that the border can meet
the block:

```
with --clue_corners                  without
row 15  corner  w1    w2             corner  w1
row 14  side    in_a  in_b           side    in_a
row 13  side    in_c  CLUE
```

A child is scored by the blocks per corner still buildable from its unused
pieces, n capped at 3:

```
term = F * u_row * (step(n_TL) + step(n_TR)),   step(0..3+) = -3, +1, +2, +3
```

`u_row` is the SD of the rest of the score on the previous row, so F is in
score-SD units. Left columns that no TL block can use are not run, and border
rows that cannot close a corner are skipped. Under `--free_edges` the top and
right edge pieces are pooled for the TR block and the witnesses. The summary
reports alive blocks per corner at the stop row and how many boards keep a
piece-disjoint TL+TR pair. In the backtracker a path ends when neither corner
stays buildable.

**`--lambda_reserve F`** reads the TOP reserve that Stage A's `--double_decker
--decker_reserve K` marked with side code 1 (only on border rows whose `Decker=` shows TOP two
tall) and charges `F * u_row` per reserve piece a board has placed. Nothing is
held, and the backtracker and the dives ignore it. Measured (16
configurations, width 20000, 26 marked pieces): at F = 2 the boards reaching
row 10 left 12.0 reserve pieces free against 7.6 at F = 0, with the same reach
(16/16), but the reserve still could not lay out row 14 on any sampled board. It
is a mild bias; the summary line `[sum] reserve at stop row` shows its effect.

### 5.13 Measured settings

Since 2026-12-28 the defaults also take `--top_columns 5`, `--pool_factor 150`,
`--bc_window 8,8`, `--backtrack_row_factor 10` and `--frac_rand 0`; the tables
below predate that. Over 2 M roots in one-hour rounds of that setting with
`--frac_rand 0.10`, roots descended from a random pick gave 1.4 to 1.9 solid
fills per 100 against 4.75 for the rest, while those descended from a
`--bc_window_accept` runner-up gave 5.0.

Since 2026-12-31 the defaults are `--beam_width 2000`, `--backtrack_row_factor 5`
and K = 3 for `--time_limit auto` (it was 10, which hardly ever cut). They spend
less time on each border and so reach more of them. No run here compares the new
trio with the old; in the table below width 1500 and factor 8 did as well as the
base, within the noise.

**The defaults: solid search, then dives** (2026-12-26). The beamer's defaults
were the setting below: `--clue_center`, width 3000, the beam to row 6
(`--backtrack_row 6`, factor 16), exhaustive to `--stop_row 10`, then the
column extension (`--backtrack_min_col 3`, `--cap_top 1`), `--lambda_J 3
--lambda_Mahalanobis 2`, and `--solid 500` (bare). Each arm changed one setting
of the base and ran 15 min on 4 threads: `--random_edges --samples 0
--rng_seed 11 --solid M --solid_min 245 --end_dive --emit_score 0`, the base
with M = 2000, the database in the page cache. Rates per hour: rows written,
rows with at least 246 / 247 solid pieces, rows with at least 460 / 462 edges
after the dives and walks, and the best.

| arm | configs | rows/h | >=246 | >=247 | >=460 | >=462 | best |
|---|---|---|---|---|---|---|---|
| **base** (M = 2000) | 8 | 24288 | 1704 | 4 | 772 | 8 | 462 |
| width 1500 | 14 | 24875 | 1753 | 16 | 830 | 8 | 462 |
| width 6000 | 4 | 23704 | 1572 | 4 | 812 | 8 | 462 |
| width 12000 | 3 | 24668 | 1604 | 4 | 788 | 12 | 462 |
| backtrack row 5 | 1 | 19741 | 1151 | 10 | 694 | 7 | 462 |
| backtrack row 7 | 86 | 25859 | 1974 | 12 | 1215 | 24 | 462 |
| factor 8 | 13 | 28996 | 2088 | 12 | 1036 | 12 | 462 |
| factor 32 | 7 | 27224 | 1828 | 8 | 876 | 8 | 462 |
| stop row 11 | 290 | 320 | 92 | 0 | 64 | 0 | 460 |
| lambda_J 2 | 8 | 27104 | 1950 | 4 | 969 | 0 | 461 |
| lambda_J 4 | 10 | 29952 | 1996 | 8 | 1052 | 12 | 462 |
| lambda_M 1 | 8 | 21196 | 1388 | 8 | 656 | 12 | 462 |
| lambda_M 3 | 8 | 23320 | 1636 | 4 | 720 | 8 | 462 |
| solid 200 | 59 | 41020 | 1984 | 4 | 2532 | 36 | 463 |
| **solid 500** | 27 | 47164 | 2872 | 8 | 2362 | 40 | 463 |
| solid 8000 | 3 | 10072 | 756 | 4 | 360 | 0 | 461 |
| solid 500, backtrack row 7 | 263 | 26356 | 1612 | 16 | 1412 | 12 | 462 |
| solid 500, dives 300, walks 1000 | 34 | 65403 | 3932 | 16 | 1606 | 12 | 463 |
| `--sideburns 3` | 4 | 23288 | 1888 | 16 | 1028 | 24 | 462 |
| `--sideburns 3`, solid 500 | 10 | 35060 | 2192 | 16 | 1824 | 28 | 462 |
| `--center_block 8 --incomplete_top` | 51 | 9832 | 440 | 8 | 588 | 28 | 462 |
| `--incomplete_top` | 2 | 6848 | 224 | 0 | 184 | 0 | 461 |
| plain `--end_dive` (no `--solid`) | 3 | 51508 | -- | -- | 4 | 0 | 460 |
| seed 12: base | 4 | 22936 | 1804 | 20 | 1108 | 16 | 463 |
| seed 12: solid 200 | 46 | 46056 | 2232 | 24 | 2992 | 36 | 462 |
| seed 12: **solid 500** | 7 | 45496 | 3072 | 20 | 2756 | 16 | 462 |

- **The solid budget matters most.** The solid stage took 10-11 of the 15
  minutes at M = 2000. At 500 a configuration's boards finish four times
  sooner, so twice as many rows pass and the dives see them: three times the
  460s and twice the 246s, on both border samples (seed 12: 2756 against 1108
  460s an hour). M = 200 writes about 8% more 460s but 30% fewer 246s; 8000
  starves the dives. Hence `--solid` bare = 500. The dives after it keep
  their 1000 dives and 3000 walk kicks: 300 and 1000 wrote more rows but a
  third fewer 460s.
- **Width, factor and the lambdas** moved the rates within the run-to-run
  noise (about +-20%, from the two base runs); `--lambda_Mahalanobis 1` was
  the weakest. Stop row 11 leaves almost nothing for the extension (80 rows in
  15 min). Backtrack row 7 helped at M = 2000, where more configurations
  meant more variety, but at M = 500 its 263 beams took half the time.
- **Top modes.** `--sideburns 3` matches the extension's tail (247s, 462s) at
  fewer rows; `--sideburns 4` found no ticket in 15 min; `--center_block 8
  --incomplete_top` and the extension's `--incomplete_top` write far fewer
  rows.
- **`--solid_min`.** Of the base's solid-searched boards 21% reach 245 and
  1.2% reach 246; dived, the 245s give 460 at 2.5% and the 246s at 12%. The 245s
  give almost three times the 460s an hour that a 246 cut would, after
  counting the dive time saved, so the default is 245 under `--end_dive` and
  246 without it (those rows are the output).
- **Against plain dives.** `--end_dive` alone (10000 dives, no `--solid`) wrote
  12877 rows in 15 min, mean 452.4, one at 460: the solid chain writes ~600
  460s in that time.

Without `--solid`, a bare run beams, searches and extends as above and writes
every row-10 board whose extension fills columns 1..3. The old defaults were
`--beam_width 250000 --stop_row 11 --backtrack_row 0 --lambda_J 1
--lambda_Mahalanobis 1 --no_clue_center` (factor 2, min_col 0 with a backtrack
row given).

**Reaching row 11.** `data/borders_annealed_fix12.csv`, `--clue_center`, 4 threads, database in the
page cache. "Reach" counts configurations with a row-11 board.

**Width and backtrack row** (32 configurations; the last two rows are rates
over 12 and 20):

| `--beam_width` | `--backtrack_row` | reach | row-11 boards | s/config | reach / core-hour | boards / core-hour |
|---|---|---|---|---|---|---|
| 10000 | off | 0/32 | 0 | 0.9 | 0 | 0 |
| 10000 | 8 | 0/32 | 0 | 0.8 | 0 | 0 |
| 10000 | 7 | 2/32 | 6 | 0.8 | ~74 | ~210 |
| **10000** | **6** | **16/32** | 47 | **1.0** | **~470** | **~1300** |
| 10000 | 5 | 12/12 | 238 | 23 | ~38 | ~760 |
| 250000 | 6 | 20/20 | 496 | 31 | ~29 | ~710 |

A narrow beam to row 6 and the exhaustive search from there is the cheapest way
to row 11 by an order of magnitude. The configurations it misses are not dead:
`--backtrack_row 5`, or a 250k beam to row 6, takes each of them to row 11 at
~25x the cost per configuration. A wide beam keeps every candidate from about
row 7 on, so width beyond ~100k mostly buys time.

**Centre-clue frame** (`--pin_clue`, 64 configurations, width 10000;
configurations reaching row 11, time):

| `--backtrack_row` | all frames | (7,7) | (7,8) | (8,8) | (8,7) |
|---|---|---|---|---|---|
| 6 | 35/64, 87 s | 19/64, 57 s | 22/64, 58 s | 6/64, 60 s | 2/64, 60 s |
| 7 | 6/64, 68 s | 7/64, 54 s | 8/64, 53 s | 0/64, 64 s | 0/64, 63 s |

A row-7 centre clue prunes one row earlier than a row-8 one; row-8 frames need
`--backtrack_row 5`. The unpinned run finds what the four pinned runs find
together at a quarter of the cost: leave `--pin_clue 0` unless the frame is
known.

**Breadth** (288 configurations, border rows 4-7, width 10000,
`--backtrack_row 6`): neither the bottom nor the column rank predicted yield
(bottoms 0-5 reached row 11 in 21-29 of 48 configurations each, with no trend),
while the border row did (19/72 on row 4, 67/72 on row 5). `--tau_bottoms/--tau_columns 0.1` on both
ranks cost nothing (168/288 against 159/288 at 0); tau 2 is near-uniform and
lost 10%. Spend the budget on border rows first.

These measurements predate `--backtrack_row_factor`: they used every row-N
candidate as a root, i.e. `--backtrack_row_factor 0`.

**Recommended pass** (the command of §3.1): width 10000, `--backtrack_row 6`,
`--stop_row 11`, 6 bottoms x 12 columns, tau 0.1; repeat promising borders with
`--backtrack_row 5`. Read the database once after boot (`cat chain.db >
/dev/null`): a cold page cache makes the first configurations 5-10x slower.

### 5.14 The run log

Each border row opens with a line carrying the run time so far,

```
========== border row 3   run 1234 s = 20.6 min ==========
```

then its rotations row as the file has it. The `[cmd]` line, printed once at the
start, is the full command (5.16). `[cfg]` lines echo the settings (and
the run code under `--prefix`), `[init]` the database, `[rank]` (`--verbose`)
the ranking per bottom.

**Compact log** (default). Two words throughout: **found** = boards that
completed the stop row; **written** = rows appended to the CSV (under
`--end_dive`, dived boards kept at `>= --emit_score`; otherwise found boards
less near duplicates, exact repeats and `--backtrack_min_col` drops). A
`[sweep]` line appears for a configuration that found something or stopped for
an unusual reason; its counts are that configuration's. The line is written in
three steps: the id (when the beam starts under `--random_edges`, when it ends
otherwise), then what the beam hands on, then the counts once the backtracking
(and the dives) are done:

```
[sweep] r1b0l1 beam: 412 roots | found=1827 dups=212 repeats=64 written=1551 wall=4.7s
[sweep] r0b0l0 beam: 1549 boards | found=1549 written=1549 best=458 wall=104.1s
```

A configuration cut short also shows `stopped=<reason> at row R` (`time`,
`interrupted`). `dups` counts boards the near-duplicate filter dropped
(5.9), `repeats` boards the backtracker reached twice (clue frames cause it),
`below_min_col` appears with `--backtrack_min_col`, `best` the best dived
score. Under `--backtrack_unlock_right`, `below_min_col` appears only for K < H,
`below_score` with `--emit_score` and no dives, and `root_repeats` counts the
roots dropped as repeats. `undived=N (time)` counts the boards the dives' time limit
left without a dive (5.11). Under `--solid`, `solid=B/P` gives the best solid
count and the boards that passed `--solid_min` (5.11a). A random-edges configuration that dies in the beam ends its line with
`died rN`. In rotations mode the configurations that found nothing
collapse into one line per run of them under a bottom, with the rows they died
at:

```
[sweep] r0b3l0-l5 x6 found=0 died r9:4 r10:2 wall=245.1s
```

so every configuration appears, in order.

**Verbose log** adds, per configuration, `[beam]` lines per row
(`cands uniq beam=n/width smax t`), the `[dfs]` line of the backtracker (roots,
roots with boards, nodes, parity and corner cuts, `cut_col` partial rows the
min-col check cut and `unknown` checks over budget, `near_dups`, boards
completing each row, extension depth; under `--backtrack_unlock_right` also
`root_repeats` and, with `--emit_score`, `cut_score`; under `--exhaust_inner_color`
`cut_exhaust`), the `[dive]` line, under `--emit_hinges` the `[hinge]` line
(5.9), and a `[sweep]`
line for every configuration in the older form:

```
[sweep] r0b0l0 filled=10 width=1549 reason=stop_row emitted=1549 sol_total=1549 wall=0.5s
[sweep] r0b0l0 died=1 width=1 reason=extinct(clue_row) wall=0.0s
```

`filled=R` is the last row completed with the width that completed it;
`died=R` the row that failed with the width carried into it. Consecutive
identical deaths under one bottom collapse to `l<first>-l<last> x<n>`.
`reason=extinct(clue_row)` marks a death on a row a clue constrains (a clue
pins the row under it too). `emitted` is the configuration's unique boards,
`sol_total` the run total.

**Summary.** One short line per topic, only those that apply:

```
================= run summary =================
[sum] time: init 45s, beam 11m08s, backtrack 12m10s, dives 38m12s
[sum] configs: 144, 25.5 s each; 61 reached row 11; extinct r8:20 r9:41 r10:22
[sum] backtrack: 1.23G nodes, 180 M/s; boards completing r9:5120 r10:880 r11:12345
[sum] min_col 5: column check cut 3.4M partial rows
[sum] corners: TL 61%, TR 55%, both 40%, pair 31%
[sum] reserve: 12.0 of 26 TOP pieces free
[sum] boards: found 12345, near-dups 2345, repeats 12, below min_col 9000, dived 988, written 412
[sum] scores: 458:1  457:3  456:12  455:40  454:101  453:255 ... (412 written, mean 452.9)
[sum] best boards: 458 row 120, 457 row 7, 457 row 311, 457 row 390, 456 row 2 in beam_out/beam_completions_0_11.csv
[sum] extension: mean 5.40 cols, max 9, top cap 2.31 cells per board; extended boards by cells above row 11: 32:1  31:4 ...
[sum] hinges: 144 configurations (61 with a hinge), 2 block(s), 10 lines; best: r6 9120 sets, 12 stop rows (r0b2l4); ...
[time] run ended 2026-10-01 14:03:11 UTC (wall 1:02:03)
```

Each number appears once. `configs` gives the configurations, those reaching
the stop row and the extinctions by row; `backtrack` the boards completing each
searched row; `boards` the stop-row boards found and what became of them, down
to the written ones; `corners` the share
of written boards with a TL / TR block alive, both, and a piece-disjoint pair
(5.12); `top cap` (on the extension line) the row-15 cells `--cap_top` placed per board (5.10); under
`--backtrack_unlock_right`, `unlock_right` the block, the roots searched and
dropped as repeats and the boards short of the asked layers or under
`--emit_score`, and the extension lines count whole layers and band cells
(5.9, 5.10); `reserve` the
TOP reserve left free at the stop row; `exhausted colour`
the configs by the frame colour their border used up (`--exhaust_border_color`,
5.3); `exhaust_*` the marks and the D_N histogram, the cuts by row and rule,
and the residual by row (5.9). `scores` counts the written boards by score, highest first
(at most six, `...` if there are more): the dives' matched edges under
`--end_dive`, the pieces under `--solid` alone, otherwise the matched edges of
each written partial board, as `E555_rank` scores it, with their mean. Under
`--solid`, `time` adds `solid`, `boards` the boards solid-searched and those
with `>= --solid_min` pieces, and the engine adds `solid dives` (M, boards,
best, written), `solid polish` (boards the walks improved) and `solid pieces
written`, before its stock lines. `best boards` says where the five best are: the 0-based
data row of the CSV, as `tools/E555_viewer.py FILE --row N` takes it (the file
is appended to, so rows of earlier runs count). With the extension,
`extension` gives the mean and longest extension, the top cap and the extended
boards by cells; `longest extensions` (the row of each) is left
out under `--end_dive`, whose rows are the dived boards.
`--verbose` first prints every detail line: time split, extinctions, row flow
(`attempts:candidates/retained/selected` per row), backtrack and extension
totals, end-dive totals (dives, polish gains, time and CPU use per phase, where
the written boards' breaks sit: TL and TR 4x4, the seam above the top full row,
the rest), the corner and reserve reports, the Mahalanobis spread by row.

### 5.15 Determinism

Without `--rng_seed` the master seed comes from the clock and PID and is
printed. With a seed, a run repeats on the same build and thread count; the beam
partitions work by thread, so a different thread count explores a different
beam. The beam can also rarely differ between identical runs at several threads
(observed: 1 run in 6 at 4 threads took a different row-7 beam). The
finalizer's `--no_fanout_sort` gives that up: the in-cell order then follows the
database build's thread scheduling, so its runs do not repeat. The
backtracker, the extension, `--sideburns` and the dives are exact: given the
same stop-row boards or roots they write the same file at any thread count.

### 5.16 Options

| option | default | meaning |
|---|---|---|
| `--out_dir DIR` | `beam_out` | output directory |
| `--prefix [NAME]` | -- | name every written board `NAME_<config>`; bare = a random 6-character run code, printed in `[cfg]` and `[sum]` |
| `--start_row N`, `--num_rows N` | 0, 0 = all | border rows of the rotations file (checked at startup: a missing file or a `--start_row` past its end stops the run at once) |
| `--db_file PATH` | -- | inner-database cache (~6.8 GB file) |
| `--free_edges` | off | any unused edge may end a row |
| `--random_edges`, `--samples N` | off, 1 | sample borders (5.3); 0 = unlimited bottoms |
| `--BL/--BR/--TL/--TR P` | -- | pin a corner piece (`--random_edges`) |
| `--exhaust_border_color` | off | every random border uses up one frame colour within the bottom row and column 0 rows 1..S (5.3) |
| `--exhaust_inner_color N` | 0 | use N inner colours up, inner and edge pieces, by the stop row: marked per border (edge commitment to bottom + left least likely by chance, hypergeometric p; best of (N+1)^3 lefts, x2 with `--exhaust_border_color`), beam bias, exact rules (5.9). `auto1` / `auto2`: marked after row 4 by the beam's vote, default soft check `8:10` / `8:14` |
| `--lambda_exhaust_inner F` | 0.15 | the bias, in u_row per weighted face; 0 = off |
| `--exhaust_check ROW:TOL,ROW:fK,...` or `none` | S-1:6,S:4N (auto1: 8:10,S:4; auto2: 8:14,S:13; `--blackwood`: a ramp, 5.9) | up to 16 entries; below the stop row `ROW:TOL` bounds the worse marked colour's residual, `ROW:fK` the marked faces left; `S:k` lets k marked faces stay at the stop row (`S:0` exact). Given, it replaces every default: rows not listed, the stop row too, get no check. `--verbose` prints the share cut and both measures' percentiles by row |
| `--blackwood` | off | Blackwood preset (5.9): marks c14 c22, a ramp of faces-left checks (S = 10: `2:f66,3:f49,4:f36,5:f26,6:f18,7:f14,8:f13,9:f11,10:7`); sets `--exhaust_border_color --stop_row 10 --backtrack_min_col 3 --no_top_dedup --end_dive 5000 --end_polish 6000 --parent_cap 16` unless given |
| `--incomplete_top` | off | also write stop-row boards with two of the three segments (`_partial.csv`) or segment B alone (`_partial_B.csv`); with `--backtrack_row`, stop rows with exactly one break in columns K+1..15 instead (`_partial.csv`, dived as their own batch under `--end_dive`; 5.9), and their extension past column K searched again with one break, every board's under `--end_dive` (5.10); under `--backtrack_unlock_right`, the break anywhere on columns 1..W and the layered extension's second pass (5.9, 5.10); under `--sideburns` or `--center_block`, break-free stop-row boards whose top is filled only in part instead (5.10); not unlocked without `--backtrack_row` |
| `--beam_width K` | 2000 | boards per row |
| `--stop_row R` | 10 | last row filled, 1..13 |
| `--backtrack_row N` | 6 if the stop row is above it; 0 = off | exhaustive search from row N (5.9) |
| `--backtrack_row_factor M` | 5 with the backtracker | roots = best M x width boards of row N; 0 = every candidate, raw (5.9) |
| `--root_with_Maha` | off | rank those roots with the Mahalanobis correction too; by default lookahead and closure only (5.9) |
| `--extend_nodes N` | 100000 | extension budget per board, column-major or layered; 0 = off; < 0 = no limit (5.10) |
| `--cap_top [N]` | 1 | the extension places the top-left border: every row-14 cell it fills is closed above; 0 = off (5.10) |
| `--backtrack_min_col K` | 3 with the backtracker and the column extension, else 0 | write only boards whose extension fills K columns; cuts partial rows whose column 1 cannot reach row 14 (5.10). Under `--backtrack_unlock_right H,R`: band columns left open, 0..H, default H (5.9) |
| `--no_top_dedup` | -- | keep top-row near duplicates (5.9) |
| `--sideburns K[,F]` | off | instead of the extension: complete columns 0..K-1 and 16-K..15 (K = 2..7) of every stop-row board up to row 15, re-tiling their rows 0..F (default the backtrack row; -1 = none) for pieces; one board per distinct open centre; `--extend_nodes` is its budget per board (default 10000000), shared by its four window searches; turns the near-duplicate filter off (5.10) |
| `--sideburns_top T` | 15 | with `--sideburns`: fill the bands only up to row T (above the stop row); their cells above T are left open, their pieces free, for the dives (14: row 15 and its corners open); with `--incomplete_top` the tickets go to row 15 and T (default 14) is the partials' row (5.10) |
| `--keep_fillable [B[,T]]` | off; bare = 50,30 | keep only the backtracker's boards whose open hole looks most fillable: the best B% of the stop-row boards get their extension, `--sideburns` bands or `--center_block`, and with `--solid` the best T% of the boards that makes get the search (5.10; `100,30` for the extension); B alone = search them all, 100 = keep all; not with `--incomplete_top` or `--backtrack_unlock_right` |
| `--center_block C[,R]` | off | instead of the extension: fill the C centre columns (8-ceil(C/2)..7+floor(C/2), C = 2..14) of every stop-row board up to row 15, row by row; every distinct complete block is written; with `--incomplete_top` a board without one goes to `_partial.csv` at its longest run if that completes row R (default 13); `--extend_nodes` is its budget per board (default 10000000); turns the near-duplicate filter off (5.10) |
| `--backtrack_unlock_right H[,R]` | 0 | the board is the block rows 0..R-1 whole and rows R..S x columns 0..15-H (H = 2..13; R default N+1, so no beam piece is given back; 0 also gives back the beam rows and the bottom row's band part; above S: off); rows N+1..S are searched over the block's columns and the layered extension grows the band (5.9, 5.10). With `--exhaust_inner_color`: 3x the left columns are drawn, and the marked edges the band keeps count against `S:k`; `--blackwood`'s ramp holds on the beam rows only (stop row 3), and it leaves min_col and the dives alone |
| `--beam_expand E`, `--beam_expand_row R` | 1, 7 | late width multiplier (1 = none) and its row |
| `--lambda_J F` | 3.0 | closure weight |
| `--lambda_Mahalanobis F` | 2.0 | Mahalanobis correction, in its own SD units |
| `--lambda_corners [F]` | off; bare 0.5 | top-corner supply (5.12) |
| `--lambda_reserve F` | 0 | double-decker TOP reserve penalty (5.12) |
| `--clue_center`, `--clue_corners` | on, off | clues (5.7); a `--db_file` cache holds one clue setting |
| `--no_clue_center` | -- | leave the centre clue free (not with `--clue_center` or `--pin_clue`) |
| `--free_top_clue` | off | the extension may place the top-left row-13 clue anywhere; the top-right one is left for the dives (5.7) |
| `--pin_clue N` | 0 | one centre-clue frame, 1..4; implies `--clue_center` |
| `--end_dive [M]` | off; bare 10000 (1000 under `--solid`) | finish every stop-row board (5.11) |
| `--end_polish R` | off (3000 under `--solid --end_dive`) | polish plus R kick rounds; under `--solid`, R kicks over the whole dived board (0 = climb only) |
| `--solid [M]` | off; bare 500 | the most pieces with no break, then the filter (5.11a) |
| `--solid_min K` | 246; 245 with `--end_dive` | pieces a `--solid` fill needs to pass |
| `--solid_wall_holes N` | 3 | `--sideburns` with `--solid`: cut a ticket whose open cells' walls force N or more holes (0 = off; 5.10) |
| `--emit_score S` | 450 with `--end_dive`, else 0 | matched edges a finished board needs to be written (and the stage-2 bar, 5.11); without `--end_dive`, under `--backtrack_unlock_right` only and when given, the extended board's |
| `--corner_seeds N` | 4 | corner-seeded copies per board (with `--lambda_corners`) |
| `--frac_rand F` | 0 | random selection band |
| `--parent_cap N` | 4 (16 with `--blackwood`) | children per parent in the score band; 0 = uncapped |
| `--pool_factor N` | 150 | candidate pool, x beam width; at least min(8, N) children per parent |
| `--bc_window nB,nC` | 8,8 | B/C completions scored per A record while the beam is full; each 1..128 |
| `--bc_window_accept F` | 0.9 | probability of keeping the window's best child, else its second best; the row that makes the backtracker's roots always keeps the best (5.4) |
| `--top_bottoms N`, `--top_columns N` | 10, 5 | bottoms per border row, columns per bottom; < 1 = all |
| `--tau_bottoms T`, `--tau_columns T` | 0 | ranking temperatures |
| `--bail_columns N` | 0 | abandon a bottom after N barren columns |
| `--time_limit T` | 600 | per configuration: the beam and the search, then each `--end_dive` batch again (5.11); T in seconds, or a number with `s`, `m`, `h` or `d` (`90`, `1.5m`, `2h`); `auto[,K]`: K (3) times the running median search, dive batches per board (5.11) |
| `--wall_time T` | 0 | total budget, as `--time_limit` (`3600`, `60m` and `1h` are the same); SIGINT/SIGTERM also stop cleanly (current configuration, summary), a second signal kills |
| `--max_emitted N` | 2000000 | stop after N boards written (with `--end_dive`: dived boards written; the configuration in flight finishes); partials included only under `--max_partials 0`; 0 = no cap. The default keeps an unbounded run from filling the disk (~2.1 KB a board) |
| `--max_partials N` | 2000000 with `--incomplete_top` | write at most N partials, then drop them and stop searching for one-break rows; `--max_emitted` then counts perfect boards only. Under `--end_dive` the first N one-break boards are dived (5.9). 0 = no cap of their own |
| `--emit_hinges N` | 0 | with `--backtrack_row`: count the rows the search accepts above each of its rows, and write the best per row of every N configurations, and of the run (5.9) |
| `--resume` | off | continue from `sweep_checkpoint.txt`; give the original `--start_row/--num_rows` (and `--rng_seed` at tau > 0) |
| `--threads N`, `--rng_seed S` | all, random | |
| `--verbose` | off | verbose log |

The log's `[cmd]` line, printed at the start of every run, is the full command
with every value in force (defaults included, flags that have no effect in the
run left out): copied, it replays the run. `--print_cmd` is accepted and
ignored.

**`--bc_window` measured** (two seeds, `--random_edges`, width 200000,
`--stop_row 11`, ~16 min per arm; distinct rows-0..10 foundations per minute):

| window | foundations/min | borders/hour | reached stop row |
|---|---|---|---|
| 1,1 | 657 / 600 | 234 / 260 | 61% / 52% |
| 2,2 | 824 / 759 | 174 / 181 | 70% / 60% |
| 3,2 | 913 / 804 | 154 / 151 | 83% / 83% |
| 3,3 | 867 / 795 | 147 / 147 | 77% / 69% |

A wider window examines fewer borders per hour but more of them reach the stop
row, for more foundations per minute; 3,2 and 3,3 are close. The default became
8,7, with `--bc_window_accept 0.9`, `--pool_factor 100` and `--beam_expand 1`;
since 2026-12-28 it is 8,8 with `--pool_factor 150` (5.13).

### 5.17 Performance and memory

| phase | cold | with a `--db_file` cache |
|---|---|---|
| inner database build (2 passes) | ~25-60 s | -- |
| promise sort | ~1-3 min | -- |
| startup to first configuration | ~2-5 min | ~1 s (then page-in) |

RAM: 6.4 GB database, the beam workspace (~9 KB per unit of
`beam_width x beam_expand`; ~2 GB at the defaults), ~0.4 GB tables.
`--backtrack_row` adds ~1 MB of search context per thread. The backtracker runs
at 100-200 million nodes per second on 4 threads.

---

## 6. `E555_finalizer` -- the beam restarted from a partial board

`src/B_beam/E555_finalizer.c` (shares the database module and the dive engine).

```
bin/E555_finalizer seed.txt partials.csv [rotations.csv] --finalize_from N --stop_row R [options]
```

For each input board, every piece at or below row `--finalize_from` (default 5)
is **locked**; pieces above return to the pool. The chain database is rebuilt
without the locked pieces, which shrinks it super-exponentially (a
`--finalize_from 10` database: 5.5 M records, ~2 s), and the beam grows the rows
above at full width, with the beamer's scoring, selection, parity test and
backtracker. Output and input are the same CSV dialect, so the finalizer chains
with itself and with the beamer.

### 6.1 Differences from the beamer

- **Beam rows enumerate every conflict-free (B, C) completion** of each A
  record (there is no `--bc_window`): the reduced database is sparse.
- **`--frac_rand` defaults to 0.30** and the first searched row always uses the
  full random band: the tool is meant to be re-run over the same partial
  (`--finalize_repeats N`), and the random band is what makes repeats differ.
  **`--accept_best F`** (default 1) also varies the score band: it takes each
  candidate with probability F and otherwise passes to the next.
- **`--beam_expand_row` defaults to 8** (the search starts at `finalize_from+1`).
- **The Mahalanobis spread** is taken from this row's own earlier measurement,
  then the row below, then the nearest measured row, since the rows below the
  lock were never searched.
- **Column rank** is `sum_r log1p(la_total[right[r]])` over the free rows; the
  beamer's rotation windows would count cells the lock already filled.
- The compact `[sweep]` line keeps the older fields (`filled/died`, `width`,
  `reason`, `emitted` per configuration, `sol_total` run total).

### 6.2 Input handling

- `--start_row/--num_rows` select input lines (0 = to the end). Each line is
  validated: piece types per cell, frame orientation, every match inside the
  locked region. A line with an unplaced cell at or below the lock is skipped.
- **Input dedup.** A line is hashed on what the search will see (the lock row,
  fixed sides above it, the free-piece set, the orientation); a repeat is
  skipped. `--finalize_repeats N` re-runs each line N times on purpose.
- Consecutive lines with the same locked set (plus clue pieces) reuse the
  reduced database.

### 6.3 Side modes

- **Fixed sides**: a line with all 60 border pieces placed keeps them; the left
  column is the input's, and each row's right edge is chosen from the right
  side's pieces.
- **Free edges** (automatic when the border is incomplete, as for every beamer
  partial, or `--free_edges`): all unused edges are candidates for the left
  column and the right terminals. The left column above the lock is sampled,
  `--top_columns` per repeat, each the best of 32 by rank (`--tau_columns` to
  sample instead), or **enumerated exhaustively** with `--top_columns 0`.
- **Rotations-matched**: with the optional third positional (normally the
  rotations file the beamer used), a free-mode line whose locked border matches
  a row of that file (same pieces on the same sides) gets that row's side sets
  back: the left column is enumerated from 14 edges instead of 56, and the right
  terminals and top-border demands come from the row. On the synthetic
  regression this cuts `--finalize_from 10 --stop_row 14` from 593 legal left
  columns to 2. Lines matching no row run in free mode, with a note.

### 6.4 Locked top rows

A line whose border is complete and whose ring is clean (every edge between
consecutive border pieces matched) keeps its clean top rows: `T` is the lowest
row above `--stop_row` with rows `T..15` complete and matched (`T = 15` for a
bare ring). Those rows are locked like the rows below the lock and written out.
The row under them (`T-1`, when it is the stop row) must meet row `T` exactly,
cell by cell; the backtracker then pins every cell's top colour, which makes
`--backtrack_row` the natural way to close onto a locked top. Rows between the
stop row and `T` are left open for `--end_dive`.

- `--keep_ring` also holds the right column in place (each row takes the
  input's own right edge). Use it for a ring the input built as part of a board,
  not for a witness's or a `--with_frame` band's sides, whose order is one
  random trail and often cannot be completed.
- `--free_sides` keeps the locked top rows but treats the sides as piece sets
  only (left column sampled, right edges from the side's pool).
- `--free_top` turns the top lock off.
- With `T <= 14` the corner blocks are already built, so `--lambda_corners` is
  off for that line.

### 6.5 Clues

`--clue_center/--clue_corners` hold the clues while rows above the lock are
rebuilt; without them a lock below row 7 frees the centre cell and the search
fills it with another piece (measured: 0 of 2372 boards kept all five clues
without the flags, 222 of 222 with them). A clue on a searched row is pinned
during generation; a clue on the row above pins a colour. A line whose lock
contradicts a clue is skipped.

The orientation is **read** from a line that carries a clue and **chosen** for
one that carries none: every partial locked below row 7 under `--clue_center`
has committed to nothing and is searched once per orientation its lock does not
contradict (up to 4 passes over one shared database; the clue piece set is the
same in all four). `--clue_orient LIST` (`auto` = all) or `--pin_clue N`
restricts the choice. The row-13 corner clues are reserved and attached to the
written board where their cells are empty.

### 6.6 From a double-decker witness

A Stage A witness board (4.5) with TOP two tall has complete rows 14-15, so the
finalizer locks them and grows the board from `--finalize_from 0` (1 when
BOTTOM is two tall too). Locking at row 0 rebuilds nearly the whole database
per witness (minutes, ~8 GB).

```bash
bin/E555_finalizer data/seed_Edge5.txt rotations_refined_decker.csv \
    --finalize_from 0 --beam_width 250000 --backtrack_row 6 --stop_row 11 \
    --end_dive 20000 --end_polish 50000 --emit_score 0
```

Measured on 8 witnesses (`--clue_center`, width 10000, backtrack from 6 to 11):
kept in place, the witnesses' classic sides killed half the witnesses at row 1
(one random trail order is often impossible), and the locked row 14 holds 14 of
the inner pieces that chain best with the top edges. `--free_top` reached row 11
on 1 of 12 (witness, frame) pairs, the locked variants on none. At
`--finalize_from 0` a witness is more useful for its sides than for its row 14.

### 6.7 Backtracking and end dives

`--backtrack_row N` (`--finalize_from <= N < --stop_row`) runs the beamer's
exhaustive search (5.9). With `N = --finalize_from` no beam row runs: the locked
board is the single root, split over the threads by the hand-off queue.
`--end_dive/--end_polish/--emit_score/--corner_seeds` finish every stop-row
board with the shared dive engine (5.11). `--stop_row` may be 14 (row 15 is
never searched). The finalizer has no column-major extension.

**`--freeze_clues`** holds the input's **clue regions** in place: the 2x2 blocks
at rows 7-8 x cols 7-8 (the centre, wherever the clue is or is not) and at rows
1-2 / 13-14 x cols 1-2 / 13-14 (the inner corners, each corner clue on its
block's inner diagonal). With a fixed frame a frozen corner region fixes the
whole 3x3 corner. Per line, a region is frozen when its 4 cells are placed and
matched, every edge to a cell the line holds (the lock, the locked top, the kept
ring, a left column fixed from the partial) matches, none of its cells is a beam
row, and, under `--clue_*`, it agrees with the line's clue frame (a line carrying
no clue freezes no region holding a clue cell). Its pieces are reserved, the
backtrack pins each on its cell and the colour under it, and every written board
carries them, above the stop row too; the dives never move them. One
`[freeze] line N: frozen ...; not frozen REGION (why)` line per input line; a
line that freezes nothing runs as without the flag. Only the backtrack sees the
pins, so `--backtrack_row N` is required with `N <= 6`, below the centre block:
the beam only finds the frozen pieces spent. `N <= 5` searches row 6 against the
centre block; at `N = 6` row 6 is the beam's root row and only roots that
already meet it survive. A frozen TL or TR turns `--lambda_corners` off for the
line. The backtracker's `--with_clue_regions` (9.5) cuts bands that carry the
regions: on a top-open board, with `--with_frame`, it completes the border and
the top corner blocks for this flag.

```bash
E555_backtracker seed beams.csv bt.csv --stop_row 5 --with_frame --with_clue_regions \
    --order rowmajor --break_mode any --breaks 0 --max_emitted 20
E555_finalizer seed bt.csv.stop_row5.csv --finalize_from 5 --backtrack_row 5 \
    --stop_row 12 --keep_ring --freeze_clues
```

### 6.8 Output

Boards are appended to `<out_dir>/beam_completions_finalized_<stop_row>.csv`
with ids `p<line>r<repeat>l<column>`; each line is one atomic append, so several
processes may share the file. `--keep_ids` writes `<input id>.<n>` instead,
numbered from 1 per input id in write order (lines sharing an id continue one
sequence), so a board can be traced back through several stages by its id. A
board carries rows `0..stop_row`, the locked top rows, the ring under
`--keep_ring`, and (known sides) the left column and the top-right corner, and
the frozen clue regions under `--freeze_clues`.
`--max_emitted` stops the run after N boards (the stop-row beam in flight is
written in full). `--max_per_line N` caps each input line instead: a line
writes its first N boards in write order, then the next line starts. For the
backtrack, write order is root order and DFS order, so the capped file holds the
first N boards of each line of the uncapped one, at any thread count. Neither
`--keep_ids` nor `--max_per_line` combines with `--end_dive`.

### 6.9 Choosing `--finalize_from`

On a beamer partial with a complete border (column fixed, `--top_columns`
sampling orderings), lower is better until the beam stops filling: on
`data/board_partial_row12.csv` with 12 columns, 4 reached row 11 on 8 of 12
configurations, 5 on 6, and 6 or higher on none, the beam staying below 1% of
its width (hence the default 5). With an incomplete border, `--top_columns 0`
enumeration grows explosively as rows are freed; 7 is a practical value.

### 6.10 Options

| option | default | meaning |
|---|---|---|
| `--out_dir DIR` | `beam_out` | output directory |
| `--start_row N`, `--num_rows N` | 0, 0 = all | input lines |
| `--finalize_from N` | 5 | lock rows 0..N |
| `--finalize_repeats N` | 1 | sweeps per input line |
| `--free_edges` | auto | free every edge above the lock |
| `--free_top`, `--keep_ring`, `--free_sides` | off | top-lock modes (6.4) |
| `--no_fanout_sort` | off | skip the fan-out sort of each rebuilt database: much faster rebuilds at a low lock; a parent no longer finds its most promising completions first when its quota or budget runs out, and a run no longer repeats (5.15) |
| `--clue_center`, `--clue_corners` | off | hold the clues (6.5) |
| `--clue_orient LIST`, `--pin_clue N` | auto, 0 | orientations for a clue-less line |
| `--freeze_clues` | off | hold the input's valid 2x2 clue regions in the backtrack; needs `--backtrack_row` <= 6 (6.7) |
| `--incomplete_top` | off | also write two-segment stop-row boards |
| `--beam_width K`, `--stop_row R` | 250000, 11 | width; last row, up to 14 |
| `--backtrack_row N` | off | exhaustive search (6.7) |
| `--backtrack_row_factor M` | 2 | roots of the search, as the beamer (5.9) |
| `--beam_expand E`, `--beam_expand_row R` | 4, 8 | late width |
| `--lambda_J`, `--lambda_Mahalanobis` | 1.0, 1.0 | scoring (5.5) |
| `--lambda_corners [F]` | off; bare 0.5 | top-corner supply; needs known sides |
| `--frac_rand F`, `--parent_cap N`, `--pool_factor N` | 0.30, 4, 8 | selection |
| `--accept_best F` | 1 | probability of taking each score-band candidate, else the next |
| `--end_dive [M]`, `--end_polish R`, `--emit_score S`, `--corner_seeds N` | off, off, 450, 4 | end dives (5.11) |
| `--top_columns N` | 12 | sampled columns per repeat; <= 0 enumerates all |
| `--tau_columns T`, `--bail_columns N` | 0, 0 | column sampling temperature; abandon a line after N barren columns |
| `--time_limit S`, `--wall_time S`, `--max_emitted N` | 600, 0, 0 | budgets; SIGINT/SIGTERM stop cleanly, a second signal kills |
| `--max_per_line N` | 0 = off | at most N boards per input line (6.8) |
| `--keep_ids` | off | ids `<input id>.<n>` (6.8) |
| `--threads N`, `--rng_seed S`, `--verbose` | all, random, off | |

The log's `[cmd]` line, printed at the start of every run, is the full command
with every value in force, as in the beamer (5.16). `--print_cmd` is accepted
and ignored.

---

## 7. `E555_roundhouse` -- turning the board and refilling strips

`src/B_beam/E555_roundhouse.c` (shared database module; builds its own chains).

```
bin/E555_roundhouse seed.txt boards.csv output.csv [options]
```

A row-wise search has a 16-colour frontier: it cannot be enumerated or tested
exactly. The roundhouse turns the board so that a band of W columns (the
**strip**) lies against the right border, and fills it level by level, each
level one chain of `W-1` inner pieces plus a right-edge terminal. The frontier
is W colours wide, which makes exact search and an exact relaxation possible.

### 7.1 The width-W database and the oracle

Only edge-terminal chains of length W are needed:

| W | cells | records (no exclusions) | size | frontier states |
|---|---|---|---|---|
| 5 | 7.10 M | 228.7 M | 0.51 GB | 417,605 |
| 4 | 418 k | ~5.0 M | ~11 MB | 24,565 |
| 3 | 24.6 k | ~108 k | ~0.3 MB | 1,445 |
| 2 | 1.4 k | ~2.3 k | trivial | 85 |

Excluding the retained board shrinks it further (a W = 5 three-round core:
47.8 M records, ~2 s). No `--db_file` is needed. The searches of a later pass
that start from one search's ties keep nearly the same pieces: one database
excluding the pieces they all keep is built per such family, and each search
takes its own by filtering it (the same records; at W = 4, 7 ms against 60 ms
for a build).

Dropping the no-reuse rule turns a strip into a layered graph (nodes
`(level, signature)`, arcs database records), and reachability in it is an
exact relaxation: a branch whose signature cannot finish the strip is cut by
one table lookup, so a live branch can only fail by piece reuse. If no start
chain is live, no pieces at all fill the band (`--verbose`: `[round] ...
status=COLOR_DEAD`).

The oracle is evaluated lazily: a state is computed when the search first asks
for it, depth first, and memoised with a generation per level. A later round is
entered once per completion of the round before, and only the walls of its
first levels change between entries, so only those levels are invalidated (the
closure seed is computed against the pieces kept at the start, a sound
superset). Every database record also caches its successor signature and piece
ids, so the search decodes only records that pass both. Measured on 671 row-11
boards (W = 4, 3 rounds, 4 threads): 39 s against 11 min for the eager-sweep
version, same depths.

- **Earlier sides** of a multi-round run must finish (the next round needs their
  wall), so they use this endpoint oracle.
- **The final side** has no such obligation: with no `--stop_row`
  it uses a **depth oracle**, the maximum number of further levels reachable
  when pieces may repeat, and cuts a branch only when that upper bound cannot
  tie the deepest board found. The deepest exact prefix is kept.
- **The final side grows from both ends.** When it ends on a corner closure,
  every node of the search from its start (after its own subtree, and before
  the first level) is also grown **back from the far end**: the closure
  chain, then level after level downward, through a reverse index of the
  database (records by left colour and top signature, built on first use;
  0.1 GB at W = 5). The far end fills levels above the node's next level, which
  stays empty, so each board has one split (its first empty level) and is
  found once; complete sides come from the start alone. Pieces from both ends
  count, and every combination of a start prefix with a far-end suffix is
  searched. The depth bound adds the most levels the far end can place,
  measured once per entry of the final side with the pieces free then, so the
  search stays exact. A side with no start chain (pinned corner, used pieces)
  is grown from the far end alone. With `--keep_base`, round 4 first lifts
  the W x W block (the base and round 1's levels 1..W-1) and searches it
  again from the corner, so the input's block is one choice among all, and
  no board is lost against keeping it. `--one_end` gives the one-ended
  search, with the block kept. Applies with any `--rounds`, but not with
  `--stop_row` or `--hold_band`/later passes (no fixed far end there).
- When the strip is the last unfilled region, a parity/supply test (every inner
  colour's surplus non-negative and even) prunes at every node.

### 7.2 Geometry

The board is mirrored by `--cw`, then turned `--rotate K` quarter-turns
clockwise, so the strip is always the rightmost W columns of the frame. Boards
are written back in the input's orientation. `--rounds` sets how many bands are
freed **and refilled** (right, then top, then left of the frame); the cuts nest,
so each round frees exactly what it will refill:

| `--rounds` | frees | kept at W = 5 |
|---|---|---|
| 1 | the right band, `16W` cells | 176 |
| 2 | + the top band, `W(16-W)` | 121 |
| 3 | + the left band, `W(16-W)`; all four corners and 54 of 60 border pieces re-searched | 66 |
| 4 | everything but the centred core (rows and columns W..15-W): all four sides re-tiled | 36 |

The last round's strip ends on a border chain closing row 15, so a successful run
ends on a complete board. `--rounds 1` covering the whole empty region either
returns a complete board or proves none exists for that core and pool.

| `--rotate` | round 1 | round 2 | round 3 | core hugs |
|---|---|---|---|---|
| 0 | right | top | left | bottom |
| 1 (default) | top | left | bottom | right |
| 2 | left | bottom | right | top |
| 3 or -1 | bottom | right | top | left |

`--cw` mirrors the board left-right (a placement `(p, (r,c), s)` becomes
`(p, (r,15-c), (4-s)&3)`) and gives the four spirals of the other handedness. It
frees no new region; it traverses each band the other way, a different search
over the same cells.

**4 rounds** keep only the core, `(16-2W)^2` cells (100 at W = 3), and re-tile
the ring around it (156 cells at W = 3, 220 at W = 5). In each round's frame:

- **Round 1** fills rows W..15-W beside the core. Its first level, next to
  the core's corner, has no level below it (that band is round 4's), so it
  starts **open**: every database record whose left colour is the core's,
  whatever its bottom colours, that passes the search's filters, tried best
  closure key first (the beamer's closure term, 5.5: `sum_c log((S_c-1)!!)`
  over the free half-edges of each colour).
- **Rounds 2 and 3** start at a corner with a border chain and end at the
  core's far row.
- **Round 4**, the final side, fills its whole band from a border chain and
  closes the corner under round 1's first level. It tries the records that
  reach deepest first, so the depth bound prunes from the start, and grows
  back from that corner wherever it stops (7.1).
- Rounds 1 and 2 end open, but the next round has to turn its corner. An end
  is live only when some border chain and records through the next round's
  first W-1 levels, walled by that end, reach a live state of that round
  (piece-blind, memoised per end: the **corner oracle**).

Rounds 1..3 must finish, so the search enumerates all their tilings: on the
synthetic solution every rotation both ways returns it at W = 3 in about
0.1 s, but on a real row-11 board at W = 4 round 2 completed ~500,000 times in
a minute and round 3 never (the pieces run out). `--trim` (7.8) is the way
past that. `--hold_band` and `--passes` above 1 are refused with 4 rounds.

**`--keep_base`** (4 rounds) also keeps the input's W pieces on frame row 0,
columns 16-W..15 (W-1 bottom edges and the bottom-right corner), when all are
placed, seated and matched among themselves (`[board] ... base=kept`, else
`base=free` and the open start). Round 1 then grows from them at level 1; its
levels 1..W-1 have no wall (the cells left of them are round 4's) and take any
inner left colour, and round 4 ends on the W x W block they form with the base,
matching it exactly. Growing round 4 from both ends (the default), round 4
lifts that block and searches it again from the corner (7.1). The use: a stop-row-11 beamer board with
`--backtrack_min_col 3 --cap_top` has a complete 4 x 4 top-left block, so
`--rotate 2 --strip_width 4 --keep_base` keeps it as the base, and the input
itself tiles rounds 1..3. It is faster than the open start, and round 4 can
always choose the input's block again (7.8).

W defaults to 4; `--strip_width 0` picks the narrowest width whose kept region
is complete and break-free (`16 - rows filled` for a board filled in whole rows).
The centre cells are inside the core at every width, so a centre clue is
inherited, never placed.

### 7.3 Output, passes and threads

The search is exhaustive (rounds 1..3 under `--trim` excepted, 7.8). Each search gets one `[board]` line:
`status=DONE` (exhausted: a complete board is a solution, otherwise no
break-free refill of these bands goes further), `BUDGET` (`--time_limit` hit),
`STOPPED` (`--wall_time`, `--max_emitted` or a signal), `SKIP` with the reason
the board cannot be cut this way (the kept region, in input coordinates), or
`DUP` (same kept region, and pass, as a search already made, whose boards are
written there). It shows `pieces=before->after`, the ties (`ties=` kept,
`apart=` how many differ by `--tie_depth`, `found=` every board at the deepest
reach), the spiral, and, when a pass fell short of its start,
`why="no RIGHT strip completes (round 2 of 3) ..."`. The summary counts
statuses, skip reasons and the rounds that never completed.

Each search keeps up to `--ties N` of the deepest boards reached (most pieces
placed). Every board at that depth is counted, and a uniform sample of up to
1024 (4N above N=256) is kept; from it the first found is picked, then each
time the board farthest from those picked (most pieces placed differently),
among those that differ from all of them at least `--tie_depth` chain levels
behind the newest placement (with a far end, behind the newest placement on
both sides of the gap: boards that differ only next to it are one variant). The summary's `ties per search` line gives the
median, 90th percentile and maximum of `found` and `apart`, to calibrate N.
Picking the most different ties instead of the first found doubles the gap
between the two closest of 4 ties (11.7 pieces moved against 5.9).
`--breaks B` also writes, per final search, its first board filled greedily
(the backtracker's stuck dive) with at most B mismatches; measured on 455-457
boards: 48 freed cells refilled for 27-40 breaks, 160 for 48-52.

**`--passes N`** (rounds 1..3) is a large-neighbourhood search over the
border, as a tree: each later pass starts one search from every tie of each
search of the pass before, reverses the spiral and ends on the same side, with
the same rounds and `--hold_band`, which keeps what the last pass left in the
far half of that side and searches the near half up to it. A branch stops
after two passes without a gain. The final searches' ties are written, up to `ties^N` boards
per input (a later search that cannot reach its start board writes the start
board). The standing use: row-11 beamer boards with `--rotate -1 --rounds 3
--strip_width 4 --passes 2 --ties 20` re-search three sides, pulling pieces
into the top gap from both directions. Measured while pass 2 still took the
earlier 4-round shape (a kept wall column and corner anchor) where it could,
on 474 distinct row-11 boards
(192 pieces), 4 threads: pass 1 adds 8 pieces on average (+24 at most), pass 2
brings it to 14.2 in 31 s (1,371 pass-2 searches, 206 of them duplicates;
2,225 boards written, two thirds at their line's best depth); with
`--tie_depth 0`, 14.7 in 46 s (41,089 boards). A third and fourth pass from
one tie each added under 0.1.

Through the distiller at equal budget (one beamer run) the 2,225 boards
finished at 463, like the raw beamer boards and the old single-line passes,
but nine of the top ten (the 463 among them) came from a pass-1 tie other than
the first. The 41,089 boards of `--tie_depth 0` (10 min to distil) also gave
463, twice. Finished directly with the diver (5,000 dives, 2,000 polish
rounds), 150 of these beamer boards scored 457.75 on average against 457.09
for their deepest roundhouse board. That is one beamer run, too few boards to
judge, and the diver's broken-edge finish is not what the roundhouse aims at:
extending a board without breaks.

Everything goes to the output CSV (replaced at startup), canonical rows with
ids `<input-id>_<line><tag><n>`, or
`<input-id>_<line>p<pass><tag><n1>-<n2>...` with `--passes` (the tie picked in
each pass): tag `s` solved, `d` deepest, `j` hold-join (a held half met with a
mismatched seam), `f` break-filled, `i` the input unchanged. A break-free
partial's score is `480 -` the junctions its holes leave open. `outputs.txt` is
written beside it.

Every searched board leaves at least one row, so roundhouse calls chain
without losing boards. A result scoring below its input is not written; a
board none of whose results reaches its input's score is written as it came
(`i`). A `DUP` board counts its twin's results, so it is written back only
when they score below it. A board identical to one already written is not
written again; `[sum] not written:` counts both kinds. `--emit_any` writes
every result instead, even below the input, and no input. `SKIP` boards (not
searched) are not written.

Threads: with at least as many searches in a pass as threads, and always with
`--rounds 1`, each thread runs its own (its own database and oracles; with as many families as threads, a
family's searches run on one thread and share its database); with fewer, they
run one at a time, the database and oracle sweeps use every thread, and round
1 is cut into subtrees the threads share, with one deepest-board bound. Which
ties are kept can then depend on thread timing. `--verbose` adds per-round,
oracle and database lines, a `[result]` line per board and a `[progress]` line
every minute.

`--clue_center` only verifies (the centre is in the core); `--clue_corners`
holds the four corner clues, which the rounds do free, by filtering records and
barring clue pieces from other cells. The oracle stays clue-blind.

### 7.4 Input requirements

Only the kept region is validated, completely: every cell placed, every piece
legal against the frame, every junction matched. Anything outside it is freed,
so broken top rows are fine; a break inside the core is refused with its
location. Inputs are deduplicated on the core. A mid-spiral board feeds the next
run directly if the chosen rotation's core lies in its filled part.

Expected branching per level, `mean_cell x (avail_inner/196)^(W-1) x
(avail_edge/56)`, is ~7.4 at W = 5 in round 1 and ~0.09 at the start of round 3:
the last round is subcritical at every width, and on the real seed strips die
well short of the top. The useful output is the deepest board, for Stage C.

### 7.5 Options

| option | default | meaning |
|---|---|---|
| `--rounds N` | 3 | 1..4 bands; 4 keeps only the centred core (7.2) |
| `--strip_width W` | 4 | 2..5; 0 = narrowest usable (`--columns`: the window, 1..8, default 3) |
| `--rotate K` | 1 | -3..3 quarter-turns before the cut (`--columns`: default 0; `--trim`: by default the final side is each board's emptiest one) |
| `--ccw` / `--cw` | `--ccw` | spiral direction (of pass 1) |
| `--columns [a,b,..]` | off | slide a W-column window across the frame, refilling it from the bottom; no column ends lower. With a list, only the windows starting at those frame columns, in that order (7.6) |
| `--reflow [a,b,..]` | off | free the `--columns` windows and write every break-free re-tiling of their cells (same cells, same score), each board once (7.7) |
| `--hold_band` | off | rounds 1..3: keep the occupied cells in the half of the final side opposite the traversal and search the other half (7.3) |
| `--keep_base` | off | 4 rounds: also keep round 1's base (frame row 0, columns 16-W..15) when the board has it complete and matched; round 1 grows from it, round 4 lifts the W x W block it ends in and searches it again from the corner (with `--one_end` or `--stop_row`: ends on it) (7.2) |
| `--one_end` | off | grow the final side from its start only; default: from every node, also back from its far end (the closing corner; with `--keep_base` the block is searched again), pieces of both ends counted (7.1) |
| `--trim [N]` | off | 4 rounds: sample rounds 1..3 with beams, round 4 exact from each set of sides they complete. Alone: beam after beam, each finding other sides, until `--time_limit` or until no new sides complete. With N: one beam of N boards (7.8). Off (or 0) = exhaustive |
| `--no_edge` | off | ignore the frame: edge and corner pieces are taken off and their cells stay empty; a side of W is W-1 layers of inner pieces; turns `--emit_any` on (7.9) |
| `--passes N` | 1 | rounds 1..3: passes, alternating direction, each from every tie of the last (7.3) |
| `--stop_row R` | -- | stop the final side at frame level R (not with `--hold_band` or `--passes` above 1) |
| `--BL/--BR/--TL/--TR P` | -- | pin a corner piece by its role on the input board |
| `--ties N`, `--tie_depth N` | 1, 2 | most different boards kept per search, and how much they differ (7.3; `--reflow`: variants per input, default all, and the rows below a column's top a change must reach, default 0, 7.7) |
| `--breaks B` | 0 | greedy fill with at most B mismatches (`--columns`: each column may hold B breaks, on its pieces' left or bottom sides, 7.6) |
| `--time_limit S` | 600 | seconds per search (bare `--trim`: default 180; `--columns`: per window, default 10; `--reflow`: per window, default none) |
| `--wall_time S`, `--max_emitted N` | 0, 0 | per run |
| `--emit_any` | off | write each search's results even when they score below its input (default: such results are dropped and the input is written back, tag `i`, 7.3) |
| `--clue_center`, `--clue_corners` | off | 7.3 |
| `--start_row N`, `--num_rows N` | 0, 0 = all | input window |
| `--threads N`, `--verbose`, `--print_cmd` | all, off, off | 7.3 |

### 7.6 `--columns` -- sliding column windows

```
bin/E555_roundhouse seed.txt boards.csv output.csv --columns [a,b,..] [--strip_width W] [--rotate K] [--cw]
```

A separate mode on the same frame. A window of W columns (default 3) slides
across the frame one column at a time (windows at columns 0..16-W). Each
window is freed from frame row 0 up, border cells included, and refilled from
the bottom by exhaustive backtracking with the freed pieces and every piece not
on the board. A column's height is its filled cells contiguous from row 0. The
columns of a window end at their own heights, but none may end lower than it
started: the cells below the start heights must all be refilled, break-free,
and only those above may stay empty. The refill with the most pieces, then the
tallest columns from left to right (the first found among equals), replaces the
window only when it places more pieces than were freed; otherwise the window
stays as it was. Each window sees the windows before it, and a window whose
columns are all complete is skipped. A piece above a gap in its column, and a
clue piece on its cell under `--clue_center`/`--clue_corners`, stays where it
is and the refill must match it; an empty clue cell takes only its clue piece.

A list after `--columns` searches only the windows starting at those frame
columns (each 0..16-W), in the order given; a repeat searches a window again
after the ones before it have changed. The numbers are frame columns, as in the
`[window] cols=` lines: at `--rotate 0 --ccw` the input's columns, otherwise
counted from the edge where the full sweep starts (table below). For example,
beamer boards written with `--backtrack_min_col 3` have columns 0..3 complete:
`--columns 3,4` searches columns 3-5, then 4-6, two chances at columns 4 and 5.

The search goes row by row from the bottom. The cells below the start heights
try their own pieces first, so the first refill found is the original plus
whatever grows on it. The bound is a relaxed reach per column: how high it
could grow from its current top colour if pieces could repeat and only the
cells already on the board constrained it. A branch that cannot beat the best
refill, or that has a column unable to regain its start height, is cut. A
window that runs out of `--time_limit` (default 10 s per window here) keeps the
best refill found. Next to a complete column with no wall beside it over many
rows the refills cannot be exhausted, and those windows run to the limit.

| `--rotate` | `--ccw`: columns grow from, sweep starts at | `--cw` |
|---|---|---|
| 0 (default) | bottom, left | bottom, right |
| 1 | right, bottom | left, bottom |
| 2 | top, right | top, left |
| 3 or -1 | left, top | right, top |

One board per input is written, rows in input order, ids
`<input-id>_<line><tag><gain>`: tag `s` complete, `c` otherwise, and the
pieces added (`c0` is the input unchanged). The output does not depend on the
thread count unless a window hits `--time_limit` or `--wall_time`. Each board
gets one `[board]` line: `pieces=a->b (+d)`, the windows searched, improved,
out of time and skipped as complete, and `moved=`, the pieces placed again
below a window's start heights (mostly ones the previous, overlapping window
had just placed). `--verbose` adds a `[window]` line per searched window
(heights before and after, nodes, seconds). An input with a break, a piece
seated against the frame wrongly or a misplaced clue is reported `SKIP` with
the cell and not written. For another sweep, run it again on its output, for
example with another `--rotate`. The strip-search flags (`--rounds --passes
--ties --tie_depth --hold_band --keep_base --trim --stop_row` and the corner
pins) are refused.

**`--breaks N` with `--columns`** lets each frame column hold N breaks (N = 1:
at most 16 per board). A joint belongs to the column of the piece whose left
or bottom side it is, so a column's budget is its own; the joint on a window's
right side belongs to the column right of it. An input may then carry breaks,
and a column already holding N or more gains none. Each window is searched
twice within its `--time_limit`: first without new breaks (as without the
flag), then with them, starting from that refill so it is only replaced by a
better one. The best refill is the most pieces, then the fewest breaks, then
the tallest columns from the left; the pieces that break a side are tried
after those that match. The reach bound counts mismatches too. `[board]`
lines add `breaks=a->b` and the summary the breaks per board. The ownership
follows the frame: a board swept again at another `--rotate` may start with
two breaks in a column, which it keeps but does not add to.

Measured with `--breaks 1` on the same 671 boards (4 threads, 10 s per window):

| `--rotate` | pieces added: mean (max) | breaks per board: mean (max) | score: mean (max) | windows at the limit | wall |
|---|---|---|---|---|---|
| 0, no breaks | +39.9 (45) | 0 | 414.3 (424) | 0 | 0 s |
| 0 | +53.4 (58) | 13.9 (16) | 438.0 (449) | 0 | 2m30s |
| 2, no breaks | +45.4 (50) | 0 | 424.0 (435) | 0 | 1 s |
| 2 | +56.6 (60) | 13.8 (16) | 442.7 (451) | 86 of 9394 | 34 min |

- Every board scores higher than its break-free sweep, and the output does
  not depend on the thread count when no window hits the limit.
- A build without the break layers of the bound wrote the same boards. An
  independent enumeration with the ownership rule found the same best refill
  (pieces, breaks, heights) for the first window of 114 cut boards (one- and
  two-column windows, most of them needing breaks).
- Breaks do not make a better start for a dive: the diver finished these
  boards 7 to 8 points below the inputs, as without breaks.

Measured on the 671 row-11 beamer boards of the real puzzle (192 pieces, the
centre clue on), 4 threads, defaults otherwise. Every output was checked
outside the tool: break-free, legal against the frame, no piece twice, no
column lower.

| `--rotate` | pieces added: mean (max) | windows searched, at the limit | wall |
|---|---|---|---|
| 0 | +39.9 (45) | 9394, 0 | 0 s |
| 1 | +29.5 (43) | 2684, 90 | 4m34s |
| 2 | +45.4 (50) | 9394, 0 | 1 s |
| 3 | +41.2 (46) | 2684, 121 | 5m34s |

Heights count from frame row 0, so the rotation decides which edge the columns
hang from, whether the input's pieces lie below the start heights (freed and
refilled) or above a gap (fixed), and where the holes left over end up:

- **Rotation 0:** the columns hang from the bottom edge. Each window frees its
  36 input pieces, must put rows 0..11 back, and grows up into rows 12..15.
  Trying the original pieces first keeps the core almost as it was (0.7 input
  pieces move per board). The holes collect at the top border, which a column
  reaches only when it is full: rows 12 and 15 end 73% and 52% filled.
- **Rotation 2:** the columns hang from the empty top edge. Every input piece
  is above the gap and stays fixed, so this is a pure fill of the band. The
  top border row goes in first and ends 95% filled. The holes collect at the
  seam with row 11, where a cell must match all four sides: row 12 ends 42%
  filled.
- **Rotations 1 and 3** run along rows. Rotation 1 starts at row 10, so its
  first windows rebuild the complete rows 10 and 11 (these are the windows at
  the limit), and it reaches the top border row last (27% filled). Rotation 3
  starts at the top and builds rows 13..15 as a block hanging off the left
  edge (98% filled), so row 12 then has to match both row 11 and row 13 (3%
  filled).
- At every rotation the cells fill best where the sweep starts, because the
  pieces that fit best get used up first.

- `--cw` is within 0.8 of `--ccw` at every rotation.
- At rotations 1 and 3 the complete rows 0..11 become complete frame columns,
  so only the windows at the empty band are searched.
- The bound is exact: a build without it wrote the same boards at rotations 0
  and 2, 66 to 700 times slower. An independent plain enumeration found the
  same best refill for the first window of 293 cut boards (complete columns
  cut to random heights, some with floating pieces).
- The limit hardly matters here. On 100 of the boards, `--time_limit 0.1`
  gives the same gain as 10 (rotation 1: +28.9 against +28.7; rotation 3:
  +41.1 against +41.5), in 4 s instead of minutes.
- Wider windows gain a little more (rotation 2, 100 boards: W=1 +41.6, W=3
  +45.4, W=5 +46.3, W=8 +46.7), but from W=6 windows start hitting the limit.
- A second sweep in the same direction adds nothing; one at rotation 0 after
  rotation 2 adds +1.8.
- The fill is not a good start for a dive. The diver (`--end_dive 5000
  --end_polish 2000`) finished the swept boards 7 to 8 points below the
  inputs, lower on almost every board (rotation 2: 451.0 against 457.9 on
  average). Packing the most pieces break-free leaves the top with the pieces
  that fit worst.

---

### 7.7 `--reflow` -- every re-tiling of a column window

```
bin/E555_roundhouse seed.txt boards.csv output.csv --reflow [a,b,..] [--strip_width W] [--rotate K] [--cw] [--ties N] [--tie_depth D]
```

A third mode on the `--columns` frame, for multiplying boards rather than
growing them: the same windows (W = 3, `--rotate 0`, the same list syntax and
direction table) are freed the same way, and every **exact** re-tiling of the
freed cells is written. Every cell below a column's start height takes a piece,
break-free, from the window's own pieces and every piece off the board; the
cells above stay as they are. A variant therefore covers the same cells with
the same score, and brings pieces from off the board into the grown region (or
reshuffles its own). An input with a break is `SKIP`ped.

- **Each board once.** A variant's changed cells span frame columns m..M; it
  belongs to the first window of the sweep (or list) that covers m..M, the
  only one that writes it. Any covering window finds the same board, so this
  loses nothing, and the search cuts a branch as soon as the columns that
  would set it apart from an earlier window are all placed unchanged. A
  board reached from two inputs is written for the first.
- **Output.** Rows in input order: the input itself (`<id>_<line>i`), then
  its variants `<id>_<line>r<c0>_<n>` (window start c0, n-th kept by that
  window).
- **`--ties N`** writes at most N variants per input, the windows in turn
  (each one's first, then each one's second, ..); each window stops after N.
  Without it, every variant is written.
- **`--tie_depth D`** (default 0 here) keeps only the variants that change a
  cell at least D rows below the top of its column: 0 counts a swap in the
  stop row alone.
- **Limits.** `--time_limit` is per window and off by default: a window along
  an open side (an empty column beside full ones, as `--rotate 1` gives on a
  stop-row board) has astronomically many re-tilings, so bound those runs with
  `--time_limit`, `--ties` or `--max_emitted`. A window out of time keeps what
  it found (`BUDGET`). The variants wait in a temporary file per thread beside
  the output (removed at once, about 0.8 KB each), so memory stays flat.
- **Reporting.** `[board]` gives the windows searched, those out of time,
  the variants found and kept; `--verbose` adds a `[window]` line per window.
  The output does not depend on the thread count unless a window runs out of
  time. `--breaks`, `--emit_any` and the strip flags other than `--ties` and
  `--tie_depth` are refused.

### 7.8 `--trim` -- sampling the four sides

With `--rounds 4` the exhaustive search must go through every tiling of sides
1..3 before side 4 sees one, and from W = 4 up it never gets there (7.2).
`--trim` samples instead: beams complete sides 1..3, and side 4 is searched
exactly from every completed set, from both ends (7.1).

**One beam** (`--trim N`):
- **Layers.** Each layer places one more level of W pieces on every board it
  keeps, with every filter of the exact search. A level is scored by its
  colours before it is placed (the change of the closure key, 7.2), and only
  the 16 best levels of each board are.
- **Selection.** Boards with the same future are merged: same pieces, round,
  level and end colours, and the same colours still facing a later side. The N
  best by closure key stay.
- **Corners.** A new side starts with thousands of border chains per board, so
  only N/100 boards (at least 50) go round a corner, with that many more
  starts each.
- **The board's own sides** are kept in the beam whatever their score. When
  the input tiles sides 1..3, side 4 is always searched from it.
- **Same result at any thread count**, up to the choice among side 4's ties.

**Bare `--trim`** repeats beams until the time is over:
- The first (N = 1000) keeps the board's own sides.
- Each later one (N = 10,000) adds a little random noise to the scores, so it
  completes other sides. A set of sides already searched is skipped, and all
  beams share the deepest result.
- It ends at `--time_limit` (default 180 s here), when two beams in a row
  complete no new sides, when the first beam dropped nothing (it was the
  exhaustive search), or when the board is complete.

**Final side.** Without `--rotate`, `--trim` turns each board so that side 4 is
its emptiest side. Side 4 is the only one that may stay unfinished, so a wrong
turn loses many pieces.

**Threads and memory.** With at least as many boards as threads, each board
runs on one thread, and `--time_limit` is then seconds of one core. At
`--strip_width 5` all threads share one database of every piece, built once
(about 4 GB); narrower widths build a small one per board.

**Output.** The `[board]` line adds `beams=`, `best_beam=` (the beam that found
the result; 1 = the board's own sides or close to them) and `completions=`
(sets of sides 1..3 searched). The summary averages them and counts why the
boards ended. `--verbose` prints a `[trim]` line for every beam that gained
pieces and for the last one: N, `completions=` or `died_at=roundR/levelL`, the
boards placed, the best pieces and the seconds.

**Which width:**
- Use W = 15 - S for a board complete up to row S. A wider strip takes complete
  rows apart, and sides 1..3 give back only W levels of what it removes.
- The input should have complete left columns beside its full rows (at least
  W - 1), or `--keep_base`. Then its own sides 1..3 exist, and the first beam
  is already as good as a long search on most boards.
- **Boards with full rows and left columns:** the first beam finds what there
  is to find. Later beams complete thousands of other sides at W = 5 without a
  longer side 4, and none at all at W = 4. Use `--trim 1000`: seconds a board,
  so thousands of boards are practical.
- **Centre-block boards** at W = 5: their own sides 1..3 are not complete, so
  the first beam starts lower and later beams do add levels. Use bare `--trim`
  and give it minutes a board. At W = 4 side 3 does not complete on them.
- **`--keep_base`** starts side 1 on the board's own base, which is faster and
  keeps that corner. Without it side 4 rebuilds the corner from its far end,
  with the same number of pieces on nearly every board.

`--trim` is not exhaustive: it can miss a tiling that exists.

### 7.9 `--no_edge` -- the inner pieces alone

Takes the 60 edge and corner pieces off every board and leaves their cells
empty. `pieces=` then counts inner pieces; 196 is a complete inner board.

- **Width.** `--strip_width W` searches W-1 layers of inner pieces: W = 2 the
  outermost one only. The kept region is the same as with edges.
- **Which width.** W = 4 for boards with full rows and left columns, W = 5 for
  centre-block boards and complete boards with breaks near the border.
- **Time.** Use `--rounds 4 --trim` with a time limit: later beams add levels,
  also at W = 4.
- **Output.** `--emit_any` is always on: every search's result is written, also
  when a complete input board with a few breaks scores higher.
- **Not with** `--keep_base`, the corner pins, `--columns` or `--reflow`.

## 8. The whirlpool -- re-growing from every side

`pipeline/run_pipeline_whirlpool.sh` chains existing tools. Stage B only grows
rows upward, so the rows a board stands on are never revisited. A lap turns the
board a quarter-turn so they become columns, converts complete columns back into
complete rows, and re-grows:

```
rows 0..T full
  |- rotate +-90       tools/E555_rotate.py in.csv 1   (and 3)
  |- backtracker       --stop_row 5 --with_frame --order rowmajor --break_mode any
  |                    fills rows 0..5 and the 60 frame cells exactly
  '- finalizer         --finalize_from 5 --stop_row T  (fixed sides)
```

Four laps are one full turn. At `T = 11` a lap keeps 72 cells in place (rows
0..5 of the filled columns), rebuilds 24 in the band cut and re-grows 96, with
184 pieces free to the search; no piece survives a full turn untouched.

- `--with_frame` keeps the border through the cut (the finalizer needs all 60
  border cells for fixed sides); it drops boards whose leftover border pool
  cannot close, and it pins the side sets, not their order.
  `FIXED_BORDER=0` runs the free-border lap, which yields about ten times more
  boards at the same depth.
- Every stage writes exactly matched boards, so nothing inside the loop ranks;
  attrition (bands with no exact filling, boards that do not re-grow to T) thins
  the field, and the per-lap counts are the diagnostic.
- The cut is nearly free (one turned synthetic board gave 4.8 M exact bands in
  120 s) and the finalizer's per-band database rebuild is the whole cost, so
  `--max_emitted` (bands per lap = `2 x POP x BT_LIMIT`) defines the run.
  `BT_ORDER` changes which bands the DFS returns first; raising `BAND_ROW`
  shrinks the finalizer's database at the cost of freeing less per lap.
- `WHIRL_ROWS` should stay in 10..12: shallower floods the output, deeper leaves
  nothing for the beam.
- Clues: the finalizer needs the clue flags on every lap. The runner does not
  pass them to the cut, so a band cut below row 7 carries no clue, and the
  finalizer then searches each orientation its lock allows (a band grown a few
  rows can still hold boards in several orientations). Given the clue flags, the
  cut keeps every clue on its own cell (9.5) and the finalizer reads the
  orientation instead. The closing dive's `--holes` mask must keep the centre
  cell shut (`data/holes_open_border_TR.csv` does).
- Stage C runs once at the end on the survivors: the roundhouse
  (`--rotate -1 --rounds 3 --strip_width 4`), then the backtracker's dives.

`pipeline/run_whirlpool_jewels.sh` runs the whirlpool one board at a time under
one fixed frame. A **jewel** is four boards holding the same complete 60-cell
frame: a beamer board s1 and three boards re-grown from its left band, its
right band and its top side, so each side of s1 is the bottom of one of them.
Borders come from Stage A's `--double_decker`. Its laps, settings and files:
pipeline/README.md.

---

## 9. Stage C -- the tail

All Stage C tools read and write the canonical CSV. `--holes FILE` masks are
16x16 0/1 grids, first data line = row 0 (`data/holes_*.csv`).

### 9.1 `tools/E555_distiller.py` -- from a corpus to the boards worth closing

```bash
python3 tools/E555_distiller.py partials*.csv.gz --top 25 --out distilled.csv
```

Reads plain or gzip CSVs of partial or complete boards and keeps N = `--top`.
With P unique partials, and the options' defaults:

| stage | method | kept |
|---|---|---|
| read | drop exact repeats; group partials by placed-cell count | all unique |
| screen | best of 300 seeded dives per partial (`E555_diver --end_dive 300`), ties by closure | K = min(ceil(P/2), 400 N), split over groups |
| finish | `E555_diver --end_dive 20000 --end_polish 5000` | K |
| probe | the ender's redive at fixed work (`--reopen auto --rounds 8 --copies 8 --end_dive 3000 --end_polish 1000 --prior 1 --nogo 1`); complete inputs join here; clue pieces in place stay | 4 N |
| select | best by probed score, then probe gain, finished score, screen score, closure; a board sharing > 80% of its cells with a better one is skipped | N |

| option | default | meaning |
|---|---|---|
| `--top N` | 25 | boards kept |
| `--out FILE` | `distilled.csv` | output; `FILE.plan.sh` and `FILE_work/` go next to it |
| `--seed_file F` | `data/seed_Edge5.txt` | piece seed |
| `--screen_dives D` | 300 | screen: dives per partial |
| `--finish_keep F` | 0.5 | screen: K = min(ceil(F P), 400 N) partials kept for the finish, 0 < F <= 1 |
| `--finish_dives D`, `--finish_polish R` | 20000, 5000 | finish: dives and kick-and-polish rounds per kept board (R = 0: none) |
| `--probe_per_top M` | 4 | probe: M N boards; 0 = no probe, the best N finished boards go to the select as they are |
| `--max_agree A` | 0.8 | select: skip a board sharing more than this share of its cells with a better one; 1 skips none |
| `--threads T` | 0 (all) | threads of every diver call |
| `--prefix NAME` | -- | write the boards as `NAME_<input id>`, as the beamer's `--prefix` does |
| `--dry_run` | off | read the inputs, print the `[plan]` line (stage sizes, minutes) and stop; nothing is dived or written |

Writes `FILE` (canonical rows, best first), `FILE.plan.sh` (the
`E555_ender.py --profile deep` command for them) and `FILE_work/` (every stage's
results; a rerun resumes from it, and starts afresh when the inputs, `--top` or a
stage option differ). Every diver call is seeded and keyed on the board, so the
output is independent of `--threads` and of interruptions: SIGINT or SIGTERM
stops the diver call in flight, drops its chunk and exits (130 or 143), and the
same command resumes. A cheaper finish buys more probes:
`pipeline/run_cycles.sh` notes the setting the cloud campaign of 2026-10-28 used
(`--finish_dives 5000 --finish_polish 2000 --probe_per_top 12`). Cost per board
on 4 threads: screen 0.037 s, finish 0.75 s, probe ~7 s.

Calibration on 300 unique row-11 partials of `data/E565_FixCorners23.csv.gz`
(target: the top 10% by the mean of two full finishes; share of it held by each
predictor's top 25/33/50%):

| predictor | cost / board | Spearman | top 25% | top 33% | top 50% |
|---|---|---|---|---|---|
| closure | ~0 | +0.23 | 51% | 57% | 66% |
| best of 300 dives | 0.037 s | +0.55 | 57% | 69% | 89% |
| one full finish | 0.75 s | +0.9 | 97% | 97% | 100% |

Two full finishes of one board agree only at Spearman +0.62 (0.7 edges apart on
average), which is why the screen keeps half and the top boards are probed
before the final ranking. End to end on that corpus (`--top 5`, 4 threads,
47 min): 30,565 unique partials, 2,000 finished (best 462), output five
distinct 462s.

### 9.2 `E555_diver` -- rebuild the top and finish any board file

```bash
bin/E555_diver seed.txt boards.csv output.csv [options]
```

The diver finishes boards for score. It needs no chain database. Every board goes through the same fixed steps; the later ones are optional:

1. **Select.** `--start_row R --num_rows N` reads data rows R..R+N-1 (0-based, comments not counted). This is a record index, not a board row.
2. **Holes.** `--holes SPEC` lifts cells. SPEC is one of:
   - a 16x16 0/1 mask file, first data line = row 0 (`data/holes_*.csv`);
   - `top:K`, `bottom:K`, `left:K` or `right:K` (the outer K rows or columns);
   - `box:R0-R1,C0-C1`.

   The lifted board is an ordinary partial; nothing remembers what stood there.
3. **Clues.** `--pin_clue N` places the centre clue (piece 138) of clue frame N, using the beamer's numbering: 1 lower-left (7,7), 2 lower-right (7,8), 3 upper-right (8,8), 4 upper-left (8,7). `--clue_corners` also places that frame's four corner clues, including the two on row 13, since the diver fills every cell. A board fails if a clue cell holds another piece, or a clue piece stands elsewhere or at another spin. Such a board is dropped and counted.
4. **Backtrack** (`--backtrack`, or `--stop_row S`, which implies it). This is the beamer's trajectory (5.9, 5.10) run from the board itself. See the rules below.
5. **Dives.** The open cells are filled by the beamer's end-dive engine (5.11), with the same stages and tuning. Placed cells never move. Boards whose best reaches `--emit_score` are written as `config_id, score, pos[256], rot[256]`, best first per batch. `--end_dive 0` writes the prepared boards instead, scored by the matched edges between placed cells.

**Backtrack rules.** A cell takes an unused piece whose sides match every placed neighbour, with frame colour 0 facing exactly the board's edge.
- **Candidates.** Inner cells draw from the catalog bucket of their (left, bottom) colours, in the beamer's order. Border cells draw from the edge and corner orientations; in a framed batch (below) only the spin its rotations row deals is allowed.
- **Top supply.** While the top-border cell above is open, a row-14 piece's top colour must be the inner colour of an unused top-border candidate not yet promised to another row-14 cell. A candidate placed anywhere else spends one.
- **Without `--stop_row`.** The open cells of rows 0..14 are filled in row-major order, and the deepest zero-break prefix is kept (the first found at maximum depth).
- **With `--stop_row S`.** Rows up to S are searched exhaustively in the same order. Every board that completes them is extended column by column (column 0 from the bottom up, then column 1, and so on) over the open cells of rows S+1..14, cols 0..14. Each extension gets `--extend_nodes` nodes and keeps its deepest prefix. The board whose extension goes deepest is kept, the first found on ties, and a completely filled region ends the search.
  - A board that never completes row S keeps its deepest row prefix and is dived from there; the summary counts it as not reaching S.
- **Output and budget.** Each input gives at most one board. The budget is 10^7 nodes per board, extensions included, which is about 0.3 s. The top border and the right column above S are left to the dives, as in the beamer.
- **Parity with the beamer.** On a beamer stop-row board written with `--extend_nodes 0`, `--stop_row S` places exactly the cells the beamer's own extension places. The gate checks this board for board.

The diver deliberately has no break-tolerant search, no alternative cell orders and no enumeration of many solutions per board. For those (a band's every solution, bounded mismatches, Hall pruning), use `E555_backtracker` (9.5).

**Batches and frame.**
- **Batches.** Consecutive rows with the same config id form a batch, because stage 2 of the dives is selected within a batch. A beamer file therefore replays configuration by configuration.
- **Without `--rotations`.** Any unused edge piece may take any open border cell.
- **With `--rotations FILE`.** A beamer id `r<N>b...`, or `NAME_r<N>b...` from a `--prefix` run, holds edge pieces to the sides that row N deals them, in the backtrack and in the dives. A board whose edges do not sit where row N deals them is prepared and dived with free edges, in a run of its own under the same id. An id naming no row (finalizer, random-border or hand-made boards) is dived with free edges.
- **Determinism.** Boards are searched in parallel but each serially, and every dive's random stream is keyed by its board and `--rng_seed`. The output does not depend on `--threads`.

**Re-processing old boards.** Lift the rows an older run built, rebuild them with the current trajectory, and finish:

```bash
bin/E555_diver data/seed_Edge5.txt old_boards.csv redone.csv \
    --rotations rotations.csv --holes top:6 --stop_row 11 \
    --end_dive 10000 --end_polish 20000 --emit_score 455 --threads 16
```

- `--holes top:6` lifts rows 10-15, and rows 10-11 are rebuilt with zero breaks.
- Add `--pin_clue N` when the lifted rows include the centre clue's cell, and `--clue_corners` when they include row 13's clue cells. A clue below the lifted rows must already be on the board, or the board is dropped.
- Use `--end_dive 0` first to see how many boards reach S, and how deep their extensions go.

**Measured** on 40 row-12 partials from an older beam (`data/E565_lowB_baseline.csv`), 2000/200 dives per board:

| run | distinct boards | mean | max |
|---|---|---|---|
| `--holes top:6 --stop_row 11` | 16 | 453.8 | 457 |
| `--holes top:6`, no rebuild | 16 | 452.9 | 455 |
| the partials dived unchanged, rows 0–12 kept | 40 | 456.6 | 459 |

- Once rows 10–15 are lifted, only 16 of the 40 boards are distinct; the engine drops exact repeats. On those, the rebuild beats a plain dive of the same holed board, in less than half the time.
- Lifting rows that a beam built well costs more than rebuilding gains: dived unchanged, the original partials score higher. Lift the rows you don't trust (the top of the partial and anything above), not the rows the beam built well.

**Improving complete boards** (`--reopen SPEC`). Each complete board is cut and dived again with the complete board as its **incumbent**, so the board written is never worse than the input.
- **SPEC** is one of:
  - `auto`: the outer band of the side holding the most damaged cells, deep enough for 90% of them, at most 5 rows;
  - `auto+E`: E more rows;
  - `top:K`, `bottom:K`, `left:K` or `right:K`;
  - `box:R0-R1,C0-C1`;
  - a mask file.

  Given n times, round r uses the (r mod n)-th spec.
- A clue piece on its clue cell at its clue spin (the centre clue on any of its four cells, a corner clue on (2,2), (2,13), (13,2) or (13,13)) is never lifted: the band is dived around it, so every board written keeps it.
- `--reopen` does not combine with `--holes`, which makes every board a partial with no incumbent, nor with `--backtrack`/`--stop_row`.
- **Measured** on 24 dived-and-polished boards (459-461: `data/E565_lowB_baseline.csv` finished with 3000/10000), with `--reopen auto --copies 8` on 4 threads (`examples/11_diver_reopen.sh` runs the best):
  - 15 s per board: `--end_dive 1000 --end_polish 10000` gained +1.03 edges per board (81% of 72 runs). 500/7000, 4 copies of 2000/20000, `auto` and `auto+1` in turn, `--plateau`, and `--prior 1 --nogo 1` all came within 0.1 of it. 10000/10000 gained +0.88; 3000/1000 with `--prior 1 --nogo 1`, the best setting on the previous engine, +0.58.
  - 120 s per board, 12 of the boards: 1000/10000 +1.33 (11 improved), 10000/10000 +0.92, 3000/1000 +0.58.
  - The first seven 463s of `data/best_463.csv`, 120 s each: the first gains 2 under both settings, the other six none.

A finished board turned 180 degrees, with its top K rows lifted so that a perfect refill exists, is refilled perfectly on:
- 15 of 15 boards at K = 3-4;
- 3 of 15 at K = 6;
- 0 at K = 8.

The breaks a dive leaves in the top rows of a Stage B board are forced by the pieces left against the rows below. A gain needs the row under the damage lifted too.

**Local search on complete boards** (`--local_search SPEC`, being tried). The `--reopen` path without the lift and the dives: each round climbs the complete board itself and starts every kick-and-polish walk (5.11, Polish) from it, `--end_polish R` kicks shared by `--polish_top K` / 2 walks.
- **SPEC** is the region whose pieces may move: `all` (the whole board) or any `--reopen` spec. A re-dive's walks move only the pieces its dives placed; these may also move the clean pieces around the damage, the beam's core included under `all`.
- Never worse; clue pieces on their clue cells stay; given n times, round r uses the (r mod n)-th spec.
- `--rounds`, `--copies`, `--plateau`, `--wall_time` as under `--reopen`. `--end_polish` defaults to 10000; `--end_dive`, `--prior`, `--nogo`, `--orders` and `--corner_seeds` have no effect (a warning). It does not combine with `--reopen`, `--holes` or `--backtrack`/`--stop_row`. Partial boards in the input are dived as usual.
- **Measured** (4 threads, a quick check only):
  - 9 unpolished boards (459-461: `data/E565_lowB_baseline.csv` finished with 3000/10000), 20 s each: `--reopen auto --copies 8 --end_dive 1000 --end_polish 10000` +0.89 per board (7 improved), `--local_search auto` +0.67 (5), `--local_search all` +0.44 (3). Then 10 s of `--local_search all` on the reopened boards: nothing.
  - The 38 boards of `data/best_463.csv`, `--local_search all --end_polish 20000 --rounds 3` (about 0.4 s a board): two reach 464.

**Solid pieces** (`--solid [M]`). The engine's solid mode (5.11a) on any board file: broken joints lifted (clues in place stay), M solid dives (bare 2000) and the window-refill walks; complete boards are searched too. The fills with `>= --solid_min` pieces (default 0: all) are written, score = pieces, id tagged `_s<pieces>`. With `--end_dive` given as well, they are dived instead, then walked over the whole board with `--end_polish R` kicks (any R >= 0; `--polish_top K` sets the walks), one row each, by edges. On a beamer file with the run's settings (and `--polish_top 32`) this replays the beamer's `--solid` byte for byte. Not with `--reopen` or `--corner_seeds`.
- **Measured** on the 29,280 Dec centre-block partials (`--solid 2000`, 4 threads): 0.034 s a board; fills 248: 50, 247: 2,591, 246: 16,473, 245: 9,256, 244: 580. An exact search of each partial's open region (CP-SAT, the model of the topper's `--solid`, 9.4) found 46 partials at 248, in 37 configurations; the best fill of those configurations is 248 in 20, 247 in 15 and 246 in 2, and 15 other configurations reach 248, because the walks also move placed pieces near the holes. `--solid_min 246` passes 66% of the boards and keeps the best fill of all 37 configurations; 247 passes 9% and keeps 35.

| option | default | meaning |
|---|---|---|
| `--start_row R`, `--num_rows N` | 0, 0 (all) | input records R..R+N-1 |
| `--holes SPEC` | off | lift cells first: mask file, `top:K`/`bottom:K`/`left:K`/`right:K`, `box:R0-R1,C0-C1` |
| `--pin_clue N` | off | place clue frame N's centre clue (1..4, as the beamer) |
| `--clue_corners` | off | with `--pin_clue`: also its four corner clues; shapes `--corner_seeds` blocks |
| `--backtrack` | off | zero-break row-major fill of rows 0..14, deepest prefix kept |
| `--stop_row S` | off | rows up to S, then the column extension; the deepest extension kept (implies `--backtrack`) |
| `--extend_nodes N` | 100000 | node budget of each extension (0 = the first board to reach S) |
| `--cap_top [N]` | 1 | of the longest extensions keep the one whose top-left border closes over the most whole columns, and place that closure (0 = off); the beamer's now commits the cap inside its extension (5.10) |
| `--end_dive M` | 10000 | dives per board; 0 = write the prepared boards |
| `--solid [M]` | off; bare 2000 | the most pieces with no break: M solid dives and the walks (5.11a); with `--end_dive`, the passing fills dived |
| `--solid_min K` | 0 | `--solid`: fills need >= K pieces |
| `--end_polish R` | off | polish plus R kick rounds (`--local_search`: 10000) |
| `--polish_top K` | 64 | dives polished per board, K/2 walks (1..256) |
| `--emit_score S` | 450 | write boards whose best is >= S |
| `--rotations FILE` | free edges | hold edge pieces to their dealt sides |
| `--corner_seeds N` | 0 | corner-seeded copies (needs `--rotations`) |
| `--reopen SPEC` | off | re-dive complete boards, never worse |
| `--local_search SPEC` | off | instead of `--reopen`: walks from complete boards over SPEC (`all` or a `--reopen` spec), never worse |
| `--rounds N` | 1 | rounds from the best board so far (continue until `--wall_time` if set) |
| `--copies K` | 1 | dive each board K times on separate streams; keep the best |
| `--prior A`, `--nogo B` | 0, 0 | starting weights: +A on the incumbent's clean placements, -B on its broken cells (0..2) |
| `--plateau` | off | a round may move to a different board of equal score |
| `--orders LIST`, `--order_weight W` | `mrv`, 6 | copy k breaks cell-choice ties toward `left`, `right`, `centre`, `ends`, `top`, `bottom`, with strength W |
| `--threads N`, `--rng_seed S` | all, 1 | output independent of threads |
| `--wall_time S`, `--max_emitted N` | -- | stop after the batch in flight |
| `--print_cmd`, `--verbose` | off | |

**Summary lines.**
- `[sum] holes`: cells lifted per board.
- `[sum] clues`: pieces placed, boards dropped.
- `[sum] backtrack`: boards, the highest full row, how many reached S, and node-cap hits.
- `[sum] extension`: extension cells and whole columns, mean and max.
- Then the dive engine's lines (5.14).

`E555_diver.c` is the front end: input, preparation, batches, frame, reopen and local search. Policies and stages live in `E555_dive.c`, shared with the beamer and the finalizer.

### 9.3 `E555_ender.py` -- the closer

```bash
src/C_tail/E555_ender.py seed.txt boards.csv out.csv --profile deep [--threads N]   # python3 in front optional
```

Re-solves regions of a complete board exactly (the region's pieces may permute
within their class and re-rotate; everything else is fixed) and re-dives its
damaged band with `bin/E555_diver`. It never returns a worse board. Needs
OR-Tools.

**Model** (the Boolean encoding of Heule, *Solving edge-matching problems with
satisfiability solvers*, 2008): a literal `x[c,p,s]` per cell, piece and spin
(frame-legal only), exactly one per cell and per piece; a colour literal per cell
side and a match literal per junction and colour. The incumbent is kept feasible
(breaks <= current) and given as the hint, so CP-SAT's LNS workers start from it;
in `improve` mode a call stops at the first strict gain. Regions proved optimal or
infeasible are cached until a cell in or around them changes.

| step | region | method |
|---|---|---|
| `swap` | a maximal set of pairwise non-adjacent cells, damaged first | linear assignment: every exchange cycle over the set |
| `redive` | the band holding 90% of the damage | `E555_diver --reopen` with the band as a mask, 8 copies of 1000 dives + 10000 polish rounds |
| `window h x w` | every h x w and w x h rectangle touching a break | CP-SAT |
| `corner d` | a d x d corner block plus the frame arms beside it | CP-SAT |
| `band k` | the k rows or columns with the most damage | CP-SAT |
| `frame` | the 60 frame cells plus the damaged inner-ring cells | CP-SAT |

| profile | budget / board | threads | plan (cheapest first, restarting after every gain) |
|---|---|---|---|
| `overnight` | 180 s | 4 | swap, redive 90 s, windows 3x5 4x5 4x7, band 3 |
| `deep` | 900 s | 8 | swap, redive 180 s, windows 4x4 4x6 5x6, corner 5, redive 180 s, window 5x8, band 4, frame, corral 5x6 |
| `superdeep` | 7200 s | 12 | swap, redive 600 s (16 copies), windows 4x4 4x6 5x6, corner 6, redive 600 s one row deeper, windows 5x8 6x8, band 5, frame, corral 5x8 |

Step caps scale with `--board_time_limit`. On dived-and-polished Stage B boards
(457-463) every 4x4 window touching a break was already optimal (78/78), and no
exact region of 48-102 cells gained; the redive of the damaged rows plus the
clean row under them gained +1 on 2 of 8 boards and turned a 463 into
`data/best_465.csv`. The CP-SAT steps matter on unpolished boards. With the
redive at 1000/10000 instead of 3000/1000 `--prior 1 --nogo 1`, the overnight
plan at 30 s a board gained +0.96 edges per board on 24 such boards (459-461)
instead of +0.50: 9 boards better, none worse. Every gain there came from the
redive (none from 566 CP-SAT calls), and a re-dived band keeps gaining with
time (9.2, `--reopen`), so the redive calls get long walls.
`E555_backtracker --holes auto` (9.5) repairs boards hole by hole without
CP-SAT; it gains less than the redive, and more slowly.

**Output.** First the files, the number of boards, the threads, each plan step
with its real cap at this budget, and the latest finishing time; then per board
its score, every gain as it lands (the time into the board and the step that
found it), a progress line after two quiet minutes, and a closing line (calls,
proofs, redives, why it stopped); last, the scores before and after.

| option | default | meaning |
|---|---|---|
| `--profile` | `overnight` | plan, budget and threads above |
| `--board_time_limit S` | profile's | wall clock per input board, every call included |
| `--threads N`, `--jobs N` | profile's, threads/4 | CP-SAT workers; regions solved at once |
| `--corral` / `--no-corral` | on in deep/superdeep | when nothing gains, accept equal-break moves toward the nearest corner |
| `--redive` / `--no-redive` | on | the redive step (`--diver PATH` for another binary) |
| `--search_mode` | `improve` | `optimize` spends each call's cap |
| `--clue_center`, `--clue_corners`, `--clue_orient` | off, off, auto | pin clues in place; repair a displaced clue first |
| `--start_row`, `--num_rows`, `--shard_count`, `--shard_index`, `--resume` | 0, 0, 1, 0, off | input window and sharding |
| `--rng_seed S` | 0 = random (printed) | |
| `-v`, `--verbose` | off | also every CP-SAT call and redive; `-vv` draws each accepted region |

Advanced controls (`--show_advanced --help`):

| option | default | meaning |
|---|---|---|
| `--attempt_time S` | -- | cap every CP-SAT call |
| `--holes FILE` | -- | only these cells may move; the whole mask is also solved as one region |
| `--max_new_breaks N`, `--max_changes N` | no cap | junctions matched in the input a move may break; cells one move may change |
| `--preserve_clean` / `--no-preserve_clean`, `--preserve_side {auto,any,all,B,T,L,R}`, `--max_clean_loss N` | on, auto, -- | protect the board's clean foundation rows/columns |
| `--duplicate_policy {reuse,rerun}` | -- | exact duplicate inputs |
| `--max_passes N` | 0 = budget only | passes over the plan per board |
| `--diver PATH` | `bin/E555_diver` | the redive binary |
| `--symmetry_level`, `--linearization_level`, `--log_search` | solver defaults | OR-Tools controls |

### 9.4 `E555_topper.py` -- CP-SAT break minimizer over border bands

OR-Tools CP-SAT over the open cells of a band: per cell (piece, spin, four
exposed colours) with allowed-assignment tables filtered by the frame rule and
all-different per piece class. The objective is lexicographic by dominating
weights: (1) total breaks, (2) the distance of each break to its nearest
horizontal border `min(row, 15-row)`, (3) the distance along it to the nearest
corner `min(col, 15-col)`. Worst case 7 + 7, and the four corners share the
load. `--pull_to` moves that target: `top_centre` (row 15, columns 7-8, where a
`--sideburns` board keeps its breaks) or `box:R0-R1,C0-C1` (rows R0..R1, columns
C0..C1; `box:15,7-8` is `top_centre`). Then (2) and (3) measure the rows and the
columns to that rectangle, and in `--solid` mode the hole bias measures to it, not to
the frame (being tried).

- `--side` opens bands `--band_depth` (default 4) deep: `T` (default), `B`,
  `R`, `L`; L-shapes `TR`, `TL`, `BR`, `BL`; pairs `TB`, `LR`.
- `--locked_rows N` unsets the outermost N rows/cols of each band and keeps them
  empty for the run, so the next, narrower pass can refill them (a sliding
  window). A break cell is freed only if it lies in or touches the band.
- `--holes FILE` replaces the bands with an explicit mask, taken literally.
- `--top N` returns N distinct boards: each further rank is re-solved under a
  no-good cut requiring `--beam_diff` (default 4) differing cells from every
  earlier rank, with at most `--beam_slack` (default 1) extra breaks.
- `--clue_center/--clue_corners/--clue_orient` pin the clues (all four corner
  clues can be enforced here).
- Budgets: `--time_limit` (300 s per board, split over ranks), `--stall_time`
  (120 s), `--threads` (8).

**Solid mode** (`--solid`): the most pieces with no break, where cells may stay
empty. Open: every empty cell and both pieces of every broken joint (a pinned clue
stays), plus `--holes FILE`, else `--halo D` (D layers of placed cells around the
empty ones), else a `--side` band when `--band_depth` is given. Each rank is solved
in two phases:

1. **Pieces.** Maximise the pieces placed, with 90% of the time. With
   `--solid_min K` the model requires at least K, so INFEASIBLE proves that no fill
   of the region reaches K, and nothing is written for that board.
2. **Bias.** Keep at least that many pieces and minimise the *hole bias*: 8 per edge
   between an empty cell and a placed piece, plus each empty cell's distance to the
   nearest frame side (0..7). Empty cells that touch come first, then those near the
   frame. Reflow and the solid dives use the same bias.

The score field is the pieces placed, so `sort -k2,2nr` ranks by solid count. The log
gives `placed a->b (proved the most | bound B)` and the bias. A wide region is
warm-started from a quick solve of the empty cells alone; if the wide solve finds nothing
in time, that fill is written (else the board as it starts). `--det_time D` also bounds
each board by CP-SAT's deterministic time (counted work); at `--threads 1` with a fixed
`--rng_seed`, the output repeats exactly. Not with `--locked_rows` or `--relax_breaks`.

- **Fast:** `--solid --time_limit 5 --threads 1`, one process per core over
  `--start_row/--num_rows`. On 43 centre-block partials (40 open cells), 42 were proved
  optimal at a mean of 245.9 pieces, mostly in under a second each.
- **Thorough:** `--solid --halo 1 --solid_min K+1 --time_limit 600 --threads 4`
  asks whether an elite board with K pieces can take one more piece when its pieces
  next to the holes may move as well. Not proved in 270 s on a 248 board (58 open
  cells).

| option | default | meaning |
|---|---|---|
| `--side`, `--band_depth N` | T, 4 (none under `--solid`) | bands to open |
| `--locked_rows N` | 0 | outer rows/cols of each band unset and kept empty |
| `--holes FILE` | -- | explicit mask instead of bands |
| `--top N`, `--beam_diff N`, `--beam_slack N` | 1, 4, 1 | distinct ranks per board |
| `--beam_diff_mode {piece,placement}` | piece | whether a rotation-only change counts as a difference |
| `--rank1_fraction F` | 0.60 | share of the board's time reserved for rank 1 when `--top > 1` |
| `--relax_breaks` | off | let the break count trade against a longer corner pull |
| `--pull_to SPEC` | `corner` | where breaks (`--solid`: empty cells) go: `corner`, `top_centre` or `box:R0-R1,C0-C1` |
| `--solid` | off | the most pieces with no break (above); score = pieces |
| `--solid_min K` | -- | `--solid`: require at least K pieces; INFEASIBLE proves none |
| `--halo D` | -- | `--solid`: also free D layers of placed cells around the empty ones |
| `--det_time D` | off | also stop each board after D units of CP-SAT deterministic time |
| `--clue_center`, `--clue_corners`, `--clue_orient` | off, off, auto | clues |
| `--time_limit S`, `--stall_time S` | 300, 120 | per board (split over ranks); per rank without improvement |
| `--threads N`, `--rng_seed S` | 8, 0 = OS entropy | |
| `--symmetry_level`, `--linearization_level` | 2, 1 | OR-Tools levels |
| `--repair_hint` / `--no-repair_hint`, `--hint_conflicts N` | off, 1000 | repair the hint before search |
| `--start_row`, `--num_rows` | 0, 0 = all | input window |
| `--tag_id`, `--log_search`, `--verbose` | off | append `_<score>` to ids; solver logs; telemetry |

`pipeline/topper_sweep.sh PRESET=...` chains passes `SIDE DEPTH LOCKED`:

| `PRESET` | passes | use |
|---|---|---|
| `safe` | T 5 0; TR TL TB R L B at 3 0 | nothing is unset, so no pass makes a board worse; start here |
| `window` | T 8 3, T 6 2, T 5 1, T 4 0, TR 4 0, L 4 0 | the general sliding window |
| `deep` | each of the seven sides as a pair: a wide pass with the outer band unset (T 7 3, others 5 2), then a narrow refill (4 0, 3 0) | spend breaks to buy freedom; never prune between the two halves of a pair |
| `closeT/B/R/L` | X 6 2, X 4 0 | a hole against one border, e.g. a roundhouse `d` board |

### 9.5 `E555_backtracker` -- exact and bounded-mismatch DFS

```
bin/E555_backtracker seed.txt boards.csv output.csv [options]
```

A depth-first search over a board's empty cells (or a `--holes` region of a
complete board) with forward checking: a static (side, colour) orientation
bitset index gives every empty cell's exact-fit count in O(words), with
immediate cutoffs on an empty domain, plus a global empty-domain bound,
incremental colour/type accounting and a Hall/deficiency bound (`--hall`).
Candidates are enumerated by break class, so their break counts come from
counters rather than a scan.

`--break_mode` selects the engine:

- **`stuck`** (default): greedy dives for triage, the engine the end dives use.
  Each dive takes an exact fit where one exists and a minimal break where none
  does, never backtracks and always completes; `--restarts N` (default 50000)
  dives, best kept. Value ordering (off with `--no_lcv`) plays each candidate and
  prefers the one stranding fewest cells: about twice the cost per dive, and
  still better at equal time. Best-of-N improves only logarithmically, so more
  restarts buy little. It proves nothing.
- **`any` / `lds`**: exhaustive, iterative deepening over
  `k = input breaks .. --breaks`. An exhausted level proves no completion with
  at most k breaks exists. `--lds_max` caps voluntary mismatches per path.
  While breaks are left, lds under `mrv` and `frontier` takes a cell with no
  exact fit first (frontier: from any layer), so the forced break goes where the
  search is stuck.
- **`ratchet`**: exact search between breaks, each break kept for good. The
  exact search of `--order` runs on one thread until exhausted (or
  `--ratchet_nodes N`; default 0, no cap). At the cell where it is stuck, every
  candidate, cheapest break first, gets its own exact search, scored by
  `--ratchet_rollouts R` greedy dives (default 32). The fewest breaks to
  complete wins, then the deeper board (R = 0: the deepest). A dive completion
  within `--breaks` counts as a finished board. It proves nothing, and its
  output does not depend on the thread count unless `--time_limit` ends the
  run. The stuck cell is the one `--order` fills next: under `mrv`/`frontier`
  a cell with no exact fit first, under 2sides/4sides the first such cell of
  the outermost open layer.
  - **Order.** Use `rowmajor`. On 62-cell jewel tails it matched dives at
    equal time; on regions of 114-192 open cells it needed 4-6 fewer breaks.
    `mrv` was close; 2sides/4sides needed about 15 more.
  - **Rollouts.** They save about 10 breaks over the depth-only rule. R=100
    gained about one more break, for three times the time.
  - **Node cap.** Cap the side sweeps (`--ratchet_nodes 1000000`) and wide
    open regions (10000000). Uncapped, their first exact search does not
    finish, and the run ends without placing a break. On tails, the other
    orders exhaust in a moment.
  - **Time.** Large regions can need more than the default 30 s `--time_limit`.
- **`schedule`**: the record solvers' endgame (Blackwood's break indexes,
  Verhaard's slip array). It is a depth-first search whose breaks unlock one at
  a time as the open region fills. Only `--breaks K` is needed; the rest is set
  from the board.
  - **Unlocking.** On a region of m open cells, with K' = K minus the input's
    breaks, break j unlocks once `floor(0.7 m (j-1) / K')` of its cells are
    placed. The first break is available at once and all of them by 70% of the
    way.
  - **Ceiling.** The completion cuts use the whole ceiling. Every completion
    lowers the ceiling to its own breaks minus one, and the search goes on.
    The row written is the best board found.
  - **Restarts.** 16 searches per record (`--restarts` overrides), each capped
    at 20 M nodes. Restart 0 keeps the engine's candidate order; the others
    shuffle each break class, seeded from the board. They run in parallel on
    a record that has the machine to itself. The node caps make the output
    independent of the thread count, and there is no default `--time_limit`.
  - **Defaults.** The order is `rowmajor` unless `--order` is given.
    `--lds_max N` caps the breaks taken where an exact fit exists.
  - **Resume.** It works with `--resume`: the identifier also records the
    schedule settings and, until done, the restart, its ceiling and its node
    count. A sliced or interrupted run ends byte-identical to one run.
  - **Tuning knobs** (environment, not options):
    - `E555_SCHED_SPREAD` sets the 0.7.
    - `E555_SCHED_ISOLATED=1` forbids a candidate with two breaks, or one
      against a cell that already carries a break (Blackwood's rule).
  - **Measured** on the top rows of `data/best_465.csv` (4 threads):
    - Top 2 rows (32 cells): the proved minimum, 15 breaks, in 0.1 s.
    - Top 3 or 4 rows (48 or 64 cells): no completion within 20-30 breaks in
      20 M nodes a restart, where `stuck` dives complete at 24 in 1.3 s.
    - With isolation on, not even the 32 cells complete.
    - Use it on short tails or holes; proves nothing.

`--order` (default `mrv`, the most constrained cell) also offers `rowmajor`,
`colmajor`, `snake`, `spiral`, `centerout`, `spiralout`, and the side modes
`2sides`/`4sides` (exact layers from the sides inward; with `--breaks K` they
spend the breaks through the ratchet, their default and only break mode).
`--reverse` flips a static order's direction (for `mrv`, a column-major
tie-break); it changes the visiting order, not the solution set. `--jump` skips a
dead cell to build a large break-free partial.

**Stop bands.** `--stop_row N` / `--stop_column N` search only rows (columns)
`0..N`, clearing the rest (their pieces return to the pool), and write every
filling of the band to `<out>.stop_row<N>.csv` as a finalizer input
(`--finalize_from N`). `--reverse` anchors the band at the far side.
`--max_emitted` defaults to 1 here (0 = all, which can mean millions of bands
and gigabytes within minutes). `--with_frame` adds the 60 frame cells to the band:
frame cells the input holds are kept, missing ones are searched, and a band only
counts once its frame closes. Requires `--breaks 0` and no `--jump`.
`--with_clue_regions` adds the five 2x2 clue regions the same way (rows 7-8 x
cols 7-8, and rows 1-2 / 13-14 x cols 1-2 / 13-14; 20 cells). On a top-open
beamer board, `--stop_row 5 --with_frame --with_clue_regions` keeps rows 0..5 and
the centre block and searches the rest of the frame and the two top corner
blocks: 142 cells per band, ready for the finalizer's `--freeze_clues` (6.7).

**Clues.** `--clue_center`, `--clue_corners` (all four corner clues) and
`--clue_orient N` put the clue pieces on their cells before the search, after
`--rotate`, `--holes` and dedup, so a hole that frees a clue cell makes it
placeable and a break the clues cause counts as an input break. The orientation
is read from a board that carries a clue; `--clue_orient` applies only to a board
carrying none. A board whose clue cell is taken, or whose clue piece sits
elsewhere, is reported and not written. With a stop band every clue sits on its
own cell, inside the band or outside it: a clue already home stays through the
cut and the missing ones are placed, so the band never spends a clue piece and
each band line carries the clues, from which the finalizer reads the
orientation. `--with_clue_regions` puts every clue cell inside the band.

**Early release.** `--early_release N` stops the exact search at the first
break-free board with only N of its searched cells still empty, the last N of
`--order` (so `--reverse` moves them), and writes it as the record's board.
`--holes H --order spiralout --early_release 60 --breaks 0`, with H opening the
frame and the rings to re-grow, leaves the border ring for the CP-SAT tools.
The search above the gate is unchanged. Requires `--breaks 0`; the usage text
(run without arguments) lists where the gate falls per order.
`--early_release R,C` (row, column, 0-based) names the last cell to place
instead: each record's N is the number of its searched cells after it in
`--order` (static orders only), so `--order spiralout --reverse
--early_release 14,14` leaves the border ring. A board on which the cell is
not open is reported and not written.
`--order frontier` puts every open cell in a layer, its distance (diagonal
steps count one) to the nearest placed piece, and fills the innermost
unfinished layer first, fewest fits first: it grows outward from the placed
pieces, and `--early_release R,C` then releases after that cell's whole layer.
The run prints the first row's layer map (`#` placed, digits the layers, `*` the
release cell) with the cells per layer.
`--frame_last` searches the frame (rows and columns 0 and 15) last: no frame cell
is chosen while an inner cell is open, in any order but the greedy dives (static
orders sort the frame after the inner cells, frontier puts it in layers after the
last inner one, mrv skips it, 2sides/4sides sweep their inner layers and then the
frame cells in sweep order). The frame cells stay in every prune. With N the
open frame cells, `--early_release N` stops at the first board that places
every inner cell, leaving the edges to place last.
`--no_colour_count` (like `--no_hall`) drops a start-of-record check that sees
the cells to be released too; neither is recorded by `--resume`.
`--edge_supply` cuts a path once the open frame cells facing placed pieces need
more breaks than are left: per colour, more of them demand it than unused edge
pieces carry it on their inner face. It is Hall's bound on those cells alone,
cheap enough for every placement near the frame; at the record root it also
lifts the first break level, like Hall's root deficiency. Without it, short
searches on halo boards mostly ended on prefixes that already forced frame
breaks; with it they stop a few cells earlier with none. Not recorded by
`--resume`; refused with `--jump`, 2sides/4sides and the greedy dives.

**Closing cut.** `--closing_cut` drops a path as soon as the open cells must take
more breaks than are left. Each open cell gets a different unused piece, chosen
together for the fewest breaks with the pieces placed so far (the reflow tool's
closing score, 9.6); no filling can take fewer. Hall's bound counts a cell that
nothing fits as one break, this one counts all of its breaks.
- **Use it with `--break_mode any`**, whose search it also steers: under `mrv` it
  fills the cell with the fewest pieces left. `lds` gains little. `--holes auto`
  takes it for its exhaustive searches.
- **Result.** The same fewest breaks and the same proofs. Among boards with equally
  few breaks another one may be written. When no filling is within `--breaks`, the
  partial board written may hold a few pieces less.
- **Measured.** 1000 reflow boards with 8-9 empty cells, `--breaks 99`, 4 threads: all
  in 0.2 s; without the cut 781 of them in 100 s. Holes of 16-20 cells around the
  breaks of 464 boards, one thread: 7-19 times faster, under a second; 24 cells took
  0.1-2 s. An open corner of 68 cells stays out of reach.
- Whole boards only: refused with `--jump`, 2sides/4sides, a stop band,
  `--early_release` and `--resume`. It starts once 64 cells are open.

**Auto holes.** `--holes auto` repairs complete boards hole by hole, without
CP-SAT. For a board with B breaks:
- **Holes.** Broken junctions that share a cell form a unit. Each unit, alone
  or merged with its nearest units (up to three), is opened with a growing ring
  around it while the hole fits `--hole_cells`, plus up to 8 **donors**: cells
  elsewhere whose piece fits a hole cell on all its locked sides (at least
  two). Small holes go first.
- **Search.** Each hole is refilled under the ceiling B-1. A hole touching at
  most 3 breaks gets the exhaustive search, which finds a better board or
  proves the hole cannot improve; larger holes go to the ratchet, which proves
  nothing. `--break_mode lds|any|ratchet` forces one engine.
- **Commit.** After each batch of 16 holes the best gain is kept and the holes
  are rebuilt. A hole is searched again only once it or its border changes.

The run ends when no hole gains, or at `--time_limit` (30 s per row). The row
written is never worse than the input; unchanged and incomplete boards come
back as canonical rows. The output does not depend on the thread count unless
`--time_limit` ends the run. Refused with `--breaks`, `--break_mode stuck`,
2sides/4sides, `--jump`, a stop band, `--early_release`, `--resume`,
`--best_n` and `--max_emitted` other than 1.

**When to use it.** `E555_diver --reopen auto` (9.2) is faster and gains more,
on dived and on polished boards, so run it (or the ender) first. Auto holes
gets slower with `--hole_cells`, roughly threefold from 40 to 64 and again to
96, so raise `--time_limit` with it. On polished boards it gained only at 96,
and rarely; on the ender's output, never. Its use is a CPU-only pass that also
proves small holes optimal.

**Resume.** `--resume` splits one exact search over many short runs. Every
output row carries a resume identifier as field 3 (515 fields): where the
record's search stopped, or `done`. Fed back with `--resume`, a row goes on
from there, so the runs together search exactly the tree of one long run.
After a released board, the next run releases the next one. The row's board is
the best over all runs, never worse.
- Rows without an identifier start fresh. `--holes` and the clue flags apply to
  them only, and dedup skips those identical after `--holes`; under `--resume`
  a skipped duplicate is not written.
- Each record runs on one thread; records still run in parallel.
- `--order`, `--reverse`, `--rotate`, `--early_release` and `--frame_last` must
  match the identifier (a row without `frame_last=` was searched without it); `--threads`, `--time_limit`, `--hall` and `--edge_supply` may change between runs.
- Requires `--breaks 0` and `--max_emitted 1`. Refused with 2sides/4sides,
  `--jump`, a stop band and `--all_for_one`.
- `--resume_score S` skips, and does not write, the rows scoring below S.
- Every run ends with `output scores: ... median=M (--resume_score T keeps K)`.
  M is the true median (the mean of the middle two for an even count), T =
  ceil(M) keeps the K rows at or above it, about half. std is over n.
- A row already `done` is not written again: the file that first wrote it keeps
  it (collect the finished boards with `grep -h ';done,' s*.csv`).
- SIGINT/SIGTERM stops the running searches as their time limit would; their
  rows go out resumable, and the rows not started are copied unchanged.
- Without `--resume`, an identifier row is a plain board. Use that to finish
  the best boards with every thread.
- `rank.py --top/--out` keeps identifiers; `--rescore` drops them. The format
  is documented in `E555_backtracker.c` ("Resume identifier").

```bash
E555_backtracker seed beams.csv s1.csv --holes H --order spiralout --early_release 60 --resume --time_limit 120
E555_backtracker seed s1.csv s2.csv --order spiralout --early_release 60 --resume --resume_score M --time_limit 600
E555_backtracker seed elite.csv done.csv --breaks 0          # no --resume: all threads per board
```

**Parallelism.** One record per thread, or all threads on one record when there
are no more records than threads (`--all_for_one` forces it). The search is
bound by memory bandwidth more than by cores. It uses `popcount` heavily:
build with a native `ARCH` for real runs (`generic` is markedly slower).

| option | default | meaning |
|---|---|---|
| `--holes PATH`, `--rotate K` | --, 0 | reopen a masked region; turn K quarter-turns CCW first |
| `--holes auto`, `--hole_cells N` | --, 40 | repair complete boards hole by hole (Auto holes, above); the largest hole, donors included |
| `--break_mode`, `--breaks K` | stuck, 0 | engine (`stuck`, `any`, `lds`, `ratchet`, `schedule`); break ceiling |
| `--restarts N`, `--no_lcv` | 50000 (schedule: 16), off | dives (schedule: searches per record); value ordering off |
| `--order`, `--reverse`, `--jump` | mrv, off, off | cell order |
| `--frame_last` | off | the frame cells only once every inner cell is placed |
| `--no_colour_count` | off | skip the colour/type count (root and per placement); the no-fit cut stays |
| `--edge_supply` | off | cut on the frame's inward edges: per colour, demand above the unused edge pieces' supply |
| `--closing_cut` | off | cut on the fewest breaks the open cells must still take; for `--break_mode any` or `lds`, and `--holes auto` |
| `--hall MODE`, `--hall_stride N`, `--hall_min N` | root, 8, 32 | Hall bound: `off`, `root`, `adaptive`, `always` (`--no_hall` = off) |
| `--lds_max N` | -- | voluntary mismatches per path (lds, schedule) |
| `--ratchet_nodes N` | 0 | ratchet: node cap per exact search (0 = none; 1000000 for 2sides/4sides, 10000000 for open regions) |
| `--ratchet_rollouts R` | 32 | ratchet: dives scoring each candidate; 0 = keep the deepest |
| `--time_limit S` | unlimited exact and schedule, 30 s other mismatch modes | per record; SIGINT/SIGTERM stop every running record the same way (rows not started: copied under `--resume`, else not written), a second signal kills |
| `--max_emitted N` | 1 | completions per record (0 = all) |
| `--stop_row N`, `--stop_column N`, `--with_frame`, `--with_clue_regions` | -- | band enumeration; widen the band by the frame, by the five 2x2 clue regions |
| `--early_release N` or `R,C` | 0 | emit the break-free board N searched cells before the end, or right after cell (R,C) |
| `--resume` | off | continue each row's search from its identifier; write one on every row |
| `--resume_score S` | -- | with `--resume`: skip the rows scoring below S |
| `--clue_center`, `--clue_corners`, `--clue_orient N` | off | clues |
| `--start_row`, `--num_rows`, `--dedup`/`--no_dedup` | 0, all, dedup | input |
| `--best_n N`, `--status` | --, off | side files |
| `--threads N`, `--all_for_one`, `--verbose`, `--version`, `--print_cmd` | all | `--verbose`: statistics per row, and one example row drawn before and after its search |

Output: one best-board row per input record in `output.csv` (with `--resume`,
the identifier third; the run ends with the min/max/mean/std/median score), plus
`output.csv.checkpoint.csv` (crash recovery), `.status.csv`, `.best_pure.csv`,
`.best_mismatch.csv` and the stop-band files. The gate rebuilds the solver with
`-DVERIFY_BREAKCOUNT` to check the break counters against a full scan.

### 9.6 `E555_reflow` -- the most pieces with no breaks, and boards with another core

```bash
bin/E555_reflow seed.txt boards.csv output.csv [options]
```

Takes partial boards with one open region (typically 40-60 empty cells: top rows,
left columns, a centre block, an open side), places as many pieces as it can
**without a break**, and writes several different boards per input. It also looks
for *twins*: the same partial board with some of its whole columns or rows tiled by
other pieces, down to the frame. Boards with breaks are accepted; the pieces that
carry the breaks are lifted first. It needs no chain database.

**What to use**

| goal | options |
|---|---|
| fewest empty cells | the defaults; `--no_twins` gives the fill all the time |
| a file of many boards | first `--time_limit 5 --no_twins --top N`, then more time for the original partials of the best |
| a different deep core | `--holes top:6 --core 3 --twins_out F`, then the diver on `F` |
| other fills of the same core | `--holes SPEC --holes_only` |
| empty cells that touch each other | the default `--hole_bias` among equal fills, at no cost; `--columns` for more |
| the best score of a complete board | the diver on the partial board, rather than `--breaks` |

**Steps for each board**, sharing `--time_limit`:

1. **Fill.** Lift a window of 6-9 cells at an empty cell, search all its refills with
   the lifted and the unplaced pieces, and keep one with the fewest empty cells: of
   the first 4 equal refills, the one with the smallest hole bias (below), at random
   among equal bias (`--no_hole_bias`: at random among equals). After 4 s start again from the input board, with a few
   placed pieces exchanged for unplaced ones (`--no_swaps`: without). Pieces up to
   `--halo` layers from the empty cells may move too.
2. **Twins.** Take every group of `--twin_columns` neighbouring columns, from the
   frame up to their first empty cells, and tile it anew with its own and the
   unplaced pieces, no cell left empty. This is done from all four sides, one group
   after another (`--sides` limits them); from the left and right a group is rows.
   Small groups are searched to the end, wide ones from random starts.
3. **Fill the twins** together with the board, in rounds; the better half goes on.
4. **Last check.** Lift every group of 1 to `--check_columns` whole columns or rows of
   the best board and search all ways to place one more piece. `checked=44/44` in
   the log: no such group can hold another piece.

**Sliding columns** (`--columns`) replace the small windows of step 1. A window of
2-4 whole columns (`--strip_width`) sweeps across the board; each time the ends of
its columns are lifted and refilled by an exact search. The empty cells of a column
stay together at its end. Every sweep takes one of the `--sides` at random, many
thousand times per board, so the columns grow from each of them again and again.
`auto` takes two facing sides: `b,t` when the open region is wider than high, else
`l,r`. Unlike the roundhouse's `--columns` (7.6), equal refills are
accepted and a column may get shorter when another gains. The roundhouse's `--reflow`
(7.7) corresponds to `--twin_columns`.

**Holes** (`--holes SPEC`) free placed pieces: a 16x16 0/1 mask file
(`data/holes_*.csv`, first data line = row 0), `top:K`, `bottom:K`, `left:K`,
`right:K` or `box:R0-R1,C0-C1`; repeat it to add cells. Every other try starts with
the freed pieces in place, so a board never ends with more empty cells than it had;
the others, and the twins, start without them. Other pieces may move as usual; with
`--holes_only` they stay, as in the backtracker.

**What to expect**

- Most boards end near 10 empty cells, larger open regions a little higher. They get
  there in seconds, and more time on the same board seldom helps: each further piece is
  roughly a thousand times rarer (an estimate). Try more boards instead.
- Complete boards with few breaks are good inputs too.
- Twins do not fill better on average. They are there for their other core.
- Larger holes give more new cores, but also more empty cells, since the new core
  uses pieces the open region needed. Without `--core 3` most twins only change cells
  beside the holes. A mask open on all four sides leaves no column to tile, so it
  gives no twins.
- The diver finishes twins better unfilled (`--twins_out`) than filled.
- Of two boards with as many empty cells, the one whose cells touch usually finishes
  better. But making them touch leaves more cells empty, which usually costs more than
  it gains. `--columns` from all four sides scatters them again. The hole bias only
  chooses among equal counts: on 43 centre-block partials and 43 dived boards it left
  the empty cells as they were (9.4 and 8.9 per board) and cut the bias by 8%
  (shared edges 0.6 -> 1.7 and 0.9 -> 2.2 per board).

**Order and output.** Boards are ranked by fewest empty cells, then fewest breaks,
then (`--hole_bias`) the smallest *hole bias*: 8 per edge between an empty cell and a
placed piece, plus each empty cell's distance to the nearest frame side (0..7), so
empty cells that touch come first and then empty cells near the frame (the topper's
and the solid dives' bias). Then the highest *closing score*: the score once every
empty cell takes a leftover piece, chosen together for the most matches. Written per input: up to `--ties` fills,
at least `--min_diff` cells apart, and the best fill of **every** twin. Ids are
`<input id>_<input line>f<empty>_<k>` for fills and
`<input id>_<input line>t<side><first column>w<width>_<empty>_<k>` for twins. A board
repeated in the input, turned or not, is searched once; a board within
`--dedup_diff` cells of one already written is dropped. In the log, `groups` counts
the groups of touching empty cells, `joined` the edges inside them and `bias` the hole
bias.

**Time.** 30 s per board and thread. `--time_limit auto --wall_time S` shares S over
the boards. With more threads than boards, each board gets several independent
copies. Under `--nodes N` (work instead of time, about 5e7 a second) the output is the
same on any machine and at any thread count.

| option | default | meaning |
|---|---|---|
| `--time_limit S` | 30 | seconds per board and copy; `auto` = share `--wall_time` equally |
| `--nodes N` | off | counted work per board and copy instead of time |
| `--copies K` | threads / boards, at least 1; 1 with `--nodes` | independent searches per board |
| `--breaks N` | 0 | allow up to N breaks a board where they place more pieces; not with `--columns` |
| `--holes SPEC` | -- | free the pieces of these cells: mask file, `top:K`/`bottom:K`/`left:K`/`right:K`, `box:R0-R1,C0-C1`; repeat it to add cells |
| `--holes_only` | off | no other piece moves, except those lifted for their breaks: no `--halo`, swaps, twins or last check; not with `--columns` |
| `--halo N` | 2 | layers of placed cells around the empty ones that the small windows may move; small regions grow by themselves |
| `--no_swaps` | off | start every try from the input board itself |
| `--hole_bias`, `--no_hole_bias` | on | among refills and boards with as many empty cells (and breaks), prefer the smallest hole bias |
| `--columns [a,b,..]` | off | fill with sliding columns; the list: only windows starting at those columns (rows for the sides l and r) |
| `--strip_width LIST` | 2,3,4 | columns of a sliding window (1..8) |
| `--sides LIST` | auto | sides the twins' groups stand on (auto = all four) and the sliding columns grow from (auto = two facing sides): `b,l,t,r` |
| `--check_columns N` | 3; 0 with `--columns` | the last check, groups of 1..N columns or rows (0 = off, at most 4) |
| `--no_twins` | off | fill only |
| `--twin_columns LIST` | 4 to 12 | widths of the groups tiled anew (1..16) |
| `--core D` | 1 | a twin changes a cell at least D steps from every empty cell |
| `--max_twins N` | 4 per second, at least 20 | twins kept and filled per board and copy |
| `--twins_out FILE` | -- | the twins, unfilled |
| `--ties N` | 4 | fills written per board |
| `--min_diff D` | 4 | cells in which they differ, at least |
| `--max_empty N` | all | write only boards with at most N empty cells |
| `--top N` | off | also write the best N boards of the run, best first, to `<output>_top.csv` |
| `--dedup_diff D` | 2 | drop a board at most D cells from one written (0 = exact repeats, -1 = keep all) |
| `--clue_center`, `--clue_corners` | off | the clue pieces stay on their cells; a board without them is dropped and counted |
| `--start_row R`, `--num_rows N` | 0, 0 (all) | input rows |
| `--threads N`, `--wall_time S`, `--rng_seed S` | all, none, 1 | Ctrl-C or `--wall_time` ends cleanly: finished boards are on disk, boards in progress write their best |
| `--print_cmd`, `--verbose` | off | `--verbose`: one line per group searched |

---

## 10. Tools

- **`tools/E555_viewer.py`** -- ASCII board (`#` marks broken junctions; rows and
  columns numbered from 0), placement and match statistics, solid pieces with the
  span of the breaks, frame check; `--url_bucas` adds an e2.bucas.name URL;
  `--diff A B` compares two rows; `--row N`, `--all` (one URL per row), `--name`,
  `--no_board`, `--seed_file` (default `./seed_Edge5.txt`, then `data/`). The
  retired `--no_url` is accepted and ignored. It is also the shared Python module
  (clue table, board parsing, junctions, the solid count) that the rank tool and
  the CP-SAT tools import.
- **`tools/E555_rank.py`** -- ranks board CSVs by measures the score cannot see:
  `breaks`, `score`, `solid` (the most placed pieces that can stay with no
  mismatch between any two: placed minus a minimum cover of the mismatches, exact
  by bipartite matching; pieces beside holes count, a frame piece with a non-grey
  outward face does not), `placed`, `border`, `break_rows`, `break_cols`
  (compactness), `span` (bounding box of the breaks, `HxW`; as a key its area,
  also the `span_area` column), `clusters` (8-connected groups of break cells),
  `bad_cells` (cells touched by a break), `mismatches` and `open` (clashing vs
  half-empty junctions), `clean_b/t/l/r` (complete rows or columns from each
  border with no mismatch inside the block: a break on the seam just beyond it
  counts against the next line only) with their sum `clean` and maximum `clean_max`,
  `corner_d` (distance of the breaks to their nearest corner), `clues` (clue
  pieces in place, 0..5), `scarce` (faces of the scarcest inner colour on the
  unplaced pieces, plus those placed in `--scarce_box R0:R1,C0:C1` as if lifted;
  frame colours ignored; 0 = a colour used up; `-`, sorted last, when nothing is
  counted). `--sort` takes comma-separated keys (`--sort=-KEY`
  inverts); the table always shows the sort keys. With several inputs the `file`
  column shows the fewest trailing path parts that tell the files apart, at least
  folder/file (`beam1/out.csv`). `--out F` writes the rows re-ordered verbatim; `--rescore` rewrites
  them canonically with the score recomputed. `--diverse K` picks K boards
  farthest-first on cell agreement; `--max_agree P` drops near-duplicates;
  `--diversity_box` and `--diversity_metric {cells,fraction}` set where and how
  agreement is measured. `--group_box` / `--unique` / `--group_id` group boards by a region's
  (or the whole board's) contents, or by id, and keep `--per_group` per group
  before ranking (`--group_diverse`: the most different in `--diversity_box`,
  not the best); `--border_only` keeps boards with a clean complete border,
  `--complete REGION` those that place every cell of a region. A region
  (`--group_box`, `--diversity_box`, `--complete`) is a rectangle
  `R0:R1,C0:C1` or a 16x16 0/1 mask file in the `--holes` format.
  Output: a table (`--no_id`, `--quiet`) or CSV (`--csv`); `--count`,
  `--field NAME` and `--split KEY N A.csv B.csv` serve scripts; `--seed_file`.
  `--top N` streams with bounded
  memory (the table header then reads `N of M board(s)`, M the boards read);
  `--max_mem` (8 GB) refuses larger inputs up front.
- **`tools/E555_rotate.py`** -- turns every board by N quarter-turns clockwise
  (`--all` writes all four), losslessly and re-scored; `--holes` turns a mask
  with it (`--holes_out`; `--out` names the board file; `--seed_file`); `--rotations` turns a Stage A rotations file (a border piece's spin
  fixes its side). `--sink M` moves every piece M rows down, not losslessly: the
  bottom M rows leave the board, row 0 and rows `15-M..15` open (`16(M+2)` cells),
  giving a Stage C partial with a fresh top; `--clue_center` keeps only boards
  whose centre clue is right after the transform.
- **`tools/E555_sort_rotations.py`** -- orders a rotations file (the beamer reads
  borders in file order) by `score`, `score_dd`, a side's count, or the
  constraint-first keys `min_side`, `max_side`, `spread` (= ln max - ln min).
  `--max_top/--max_right/--max_bottom/--max_left` and
  `--min_top/--min_right/--min_bottom/--min_left` turn each row so its largest or smallest count lands
  on the named side, appending a `Turn=` note; `Score=` is not rewritten.
  `--top N` keeps the best N. Writes to stdout unless `-o`; `--seed_file` is
  read only for a turn.
- **`tools/E555_extract_consensus.py`** -- for a pool of clued partials: brings
  each board to orientation 0, builds the piece-by-cell frequency table of the
  pool, and scores each board by the mean over its cells of
  `log2(P(piece | cell) x K)` (K = 4, 56 or 196 by cell kind), leave-one-out, on
  the cells the whole pool placed (`--cells common`, so the stop row does not
  drive the ranking). `--best_top/--best_bottom` score the bag of pieces still
  to place. `--BL/--BR/--TL/--TR` filter by corner assignment. `--border_out F`
  distils the table into Stage A rows, one per corner class supported by at
  least `--min_corner_boards` boards: the best assignment (Hungarian over 56x56
  plus the 24 corner permutations) repaired by the annealer's moves until every
  side has `--min_trails` trails, within `--border_time`. It also writes
  `<stem>_frame.csv`, the 60 border pieces laid out as the maximum-consensus Euler
  trail per side (exact subset DP), a finalizer input in fixed-sides mode.
  Other options: `--metric {lift,logp,rank,top1}` (sort key; all four are
  printed), `--alpha` (smoothing, 0.5), `--loo {auto,on,off}`, `--min_support N`
  (2), `--common_frac F` (1.0), `--box R0:R1,C0:C1` (score a rectangle, canonical
  coordinates), `--band_rows D` (5) and `--min_band_support N` (25) for the bag
  scores, `--consensus_out/--consensus_in FILE` (score one corpus against
  another's table), `--top`, `--out` (rows re-ordered verbatim), `--csv`,
  `--no_id`, `--quiet`, `--count`, `--max_mem`, `--progress_every`,
  `--seed_file`; for the border search `--border_pin N` (the `--pin_clue` frame
  to emit in), `--border_rows N` (borders per corner class), `--w_consensus`
  (1.0), `--w_trails` (0.5), `--border_steps` (100000), `--border_restarts`,
  `--border_T0/--border_Tf`, `--border_seed`.
- **`tools/E555_clean_csv.py`** -- drops boards that repeat an earlier board
  with one frontier piece swapped.

---

## 11. File formats

| producer | file | layout |
|---|---|---|
| annealer | rotations CSV | `# comment` (counts, `Score=`, optional `Score_dd=`, `Decker=`, `DeckerPool=`, `Board=`, `From=`), then `id, spin[0..255]`: 60 border spins, inner pieces 0 or a side code 1/2/3 |
| annealer | `<stem>_decker.csv` | per border: `# <name> reserve SIDE=ids ...`, then `<name>, 0, pos[256], rot[256]` |
| beamer | `beam_completions_<border row>_<stop>.csv`, or `beam_completions_random_<stop>.csv` | `config_id, index, pos, rot`; under `--end_dive`, `config_id, matched, pos, rot`; ids `[prefix_]r<row>b<bottom>l<column>` (`rndb<b>l<l>` when random) |
| beamer | `..._partial.csv`, `..._partial_B.csv` | `--incomplete_top` boards: `config_id, index, pos, rot`; one-break stop rows under `--backtrack_row`, as `config_id, matched, pos, rot` with `--end_dive` |
| beamer, finalizer | `sweep_checkpoint.txt`, `outputs.txt` | resume state; files written by the run |
| finalizer | `beam_completions_finalized_<stop>.csv` | as the beamer; ids `p<line>r<repeat>l<column>` |
| roundhouse | the output CSV (third positional) | canonical; ids `<input>_<line><tag><n>`, tags `s d j f` |
| diver | the output CSV, `<out>.outputs.txt` | canonical, matched edges in field 2 |
| backtracker | output CSV, `.checkpoint.csv`, `.status.csv`, `.best_*.csv`, `.stop_row<N>.csv` / `.stop_col<N>.csv` (`_rev`) | canonical; with `--resume`, `config_id, score, identifier, pos, rot` |
| topper, ender, distiller | output CSV | canonical |

## 12. Build and test

```bash
make                  # bin/E555_beamer, E555_finalizer, E555_roundhouse, E555_backtracker, E555_diver, E555_reflow
make ARCH=v3          # x86-64-v3 (AVX2): one binary for a mixed cluster
make ARCH=generic     # CI, containers, cloud sandboxes
pip install ortools   # topper and ender only
bash tests/run_tests.sh                       # the core checks (~20 s)
bash tests/run_tests.sh beamer                # the checks of one tool (see --list for tags)
bash tests/run_tests.sh --all                 # the release gate
ARCH=generic SKIP_BEAMER=1 bash tests/run_tests.sh --all   # without the 6.4 GB database
```

`make` compiles for the build machine (`-march=native`); such a binary dies with
`Illegal instruction` on an older CPU. Changing `ARCH`/`OPT`/`CC` forces a
rebuild. The core checks include the synthetic regression: the finalizer and
the roundhouse must rediscover `data/synth_solution_480.csv` from
`data/synth_seed.txt`.

## 13. Source files

| file | role |
|---|---|
| `src/A_border/E555_edge_annealer.py` | Stage A: BEST-theorem trail counts, annealing, double decker |
| `src/B_beam/E555_database.{c,h}` | seed and catalog, chain database and cache, fan-out table, border enumeration and ranking, clue table, top-corner catalog |
| `src/B_beam/E555_beamer.{c,h}` | beam, backtracker, column-major extension, sweep driver, CLI |
| `src/B_beam/E555_finalizer.c` | beam from a partial: locking, reduced database, side modes, locked top rows |
| `src/B_beam/E555_roundhouse.c` | strip search: width-W database, oracles, spiral geometry |
| `src/C_tail/E555_dive.{c,h}` | end-dive engine: dives, cross-entropy rounds, polish, corner seeds, copies and incumbents, job queue |
| `src/C_tail/E555_diver.c` | the dive engine on any board file; `--holes`, `--pin_clue`, `--stop_row`, `--reopen`, `--local_search` |
| `src/C_tail/E555_reflow.c` | break-free fills (small windows or sliding columns), twins, `--holes` |
| `src/C_tail/E555_ender.py` | exact region re-solves and redive |
| `src/C_tail/E555_topper.py` | CP-SAT band minimizer |
| `src/C_tail/E555_backtracker.c` | exact / mismatch DFS, stop bands |
| `tools/` | viewer, rank, rotate, sort_rotations, extract_consensus, distiller, clean_csv |
| `examples/`, `pipeline/` | one script per tool; long runs |
| `tests/run_tests.sh` | the release gate (`--list` for its checks) |
| `data/` | seeds, the synthetic solution, example boards, hole masks (`data/README.md`) |
