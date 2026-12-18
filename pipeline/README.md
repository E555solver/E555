# E555 pipeline

Long, unattended runs. **These are not examples** -- they chain every stage
together and are meant to be started and left alone for hours or days. If you
have not run the tools individually yet, start with
[`../examples/`](../examples/) instead; it takes about ten minutes and the
settings here will make far more sense afterwards.

## The runners

| script | what it is | typical run |
|---|---|---|
| `run_pipeline.sh` | the whole pipeline, borders to a finished board. `BORDERS=random` samples borders from the seed; `BORDERS=annealed` searches for them with Stage A first | 30-60 min per pass |
| `run_pipeline_whirlpool.sh` | turns the board 90 degrees between every re-grow, so the buried bottom rows get re-searched too | hours, or one lap in minutes |
| `run_whirlpool_jewels.sh` | the whirlpool as a jewel finder: an annealed border, then one beamer board s1 at a time, re-grown under one fixed frame from its left band (turned counter-clockwise), its right band (turned clockwise) and then its top side, each lap keeping a K+1-row band | an hour |
| `run_board_farm.sh` | runs a pipeline pass in a loop forever, keeps only the best boards, and periodically re-attacks them | days |
| `run_farm.py` | the same idea with a different chain, and boards that graduate: built, endered once, then deeply endered into `elite.csv` and never searched again | days |
| `run_cycles.sh` | fresh boards in parallel cycles: a beam that only grows row-11 partials over many border configurations (no end dives), then the distiller on them; every cycle's best boards collect in `best.csv`. The route that made the 464s of `data/best_464.csv` (rows 4-8) | 25 min a cycle on 4 threads, as many slots as the cores allow |
| `run_halo.sh` | boards to row 12 with the top-right quadrant open (`--backtrack_unlock_right 3,8`), perfect and one-break (`--incomplete_top`), each completed by diver dives; the best few of each round polished a few seconds | hours |
| `run_anneal_finalize.sh` | probably a dead end (see its section; use `run_cycles.sh`): a record hunt without the chain database. Annealed double-decker frames give rows 0-1 from each of their four sides, the finalizer grows every turn to row 11 with every edge above free, a cheap dive screen picks the best tenth for the expensive finish | ~25 min an iteration on 4 threads |
| `topper_sweep.sh` | one plan of topper passes over a slice of a board file | minutes |
| `slurm_wrapper.sh` | runs any of the above as a batch job | -- |

```bash
bash pipeline/run_pipeline.sh                       # annealed borders
bash pipeline/run_pipeline.sh BORDERS=random        # sampled borders, start here
bash pipeline/run_pipeline_whirlpool.sh             # four laps around the board
bash pipeline/run_pipeline_whirlpool.sh WHIRL_ROWS=10   # just one lap
bash pipeline/run_whirlpool_jewels.sh DB_FILE=E555.db   # jewels for an hour, all five clues
bash pipeline/run_board_farm.sh MAX_HOURS=48        # the farm, two days
python3 pipeline/run_farm.py DB=/tmp/E555.db THREADS=10   # the graduating farm
bash pipeline/run_halo.sh TOTAL_TIME=4h             # the halo loop, four hours
bash pipeline/run_anneal_finalize.sh TOTAL_TIME=2d  # annealed bottoms to row 11, screened, the best finished; two days
bash pipeline/run_cycles.sh TOTAL_TIME=1d DB_FILE=/data/E555.db   # cycles on every core, a day
bash pipeline/run_cycles.sh INPUT=partials.csv.gz RUN_DIR=elite_out THREADS=$(nproc)   # distil one big file of partials
```

## How every runner works

The same shape as the examples: a settings block of plain assignments at the
top, edited in place or overridden by optional `NAME=value` arguments.

```bash
bash pipeline/run_pipeline.sh RUN_DIR=run7 THREADS=16 BEAM_STOP_ROW=10
```

`REPO` defaults to the script's own parent; set it if you copy a runner
somewhere else. Every stage reads the `outputs.txt` the previous tool wrote
rather than guessing filenames, and passes `--print_cmd`, so the log carries the
exact command each stage ran.

**The annealer needs at least 250000 steps.** Below that it is not merely weaker
-- it often fails to place a legal border at all. Measured on the real seed: 8
restarts x 3000 steps found 2 feasible borders, 2 x 2000 found one on one run
and none on the next, while every restart at 250000 succeeded (2/2, 4/4, 8/8).
The runners warn below the floor rather than refusing.

## The whirlpool

Every Stage B tool grows rows **upward from the bottom**: the beam advances a
row at a time and the finalizer locks rows `0..N` and frees everything above.
So the rows a board stands on were chosen early, by a beam that was guessing,
and are never revisited however often you re-grow the top.

Turn the board 90 degrees and those buried rows become *columns* on one side,
where a re-grow can reach them. What blocked that until now is that a turned
board has complete columns and the finalizer can only start from complete
**rows**. `E555_backtracker --stop_row` converts one into the other -- it
searches rows `0..N` only and emits every exact filling -- and that is the whole
reason this runner exists. One lap:

```
rows 0..T full -> rotate +-90 -> backtracker --stop_row 5 --with_frame --order rowmajor
               -> finalizer --finalize_from 5 --stop_row T -> rows 0..T full
```

`--with_frame` widens the cut to take in the outer frame, so the band carries all
60 border cells instead of the 26 a plain `--stop_row` leaves -- border cells the
turned board holds are kept, the ones it does not are searched, and a band whose
leftover border pool will not chain is dropped. That is what lets the finalizer
run its fixed-sides mode instead of falling back to `--free_edges`. It costs
population (a harder cut) and yield (fixed sides beat fewer completions out of
the same depth), so `FIXED_BORDER=0` keeps the old free-border lap for comparison.

The lap ends where it began, rebuilt from a different direction. It keeps rows
`0..5` of the turned board -- a six-deep slab against one side -- and that side
moves 90 degrees every lap, so **184 of the 256 pieces are freed and
re-searched each lap**, the four slabs hug four different sides, and no piece
survives a full circle untouched. Four laps is one full turn.

It does **not** climb: `WHIRL_ROWS` stays inside 10..12 because below 10 the
output floods (the whole stop-row beam is emitted before anything has gone
extinct) and above 12 the beam is spent and the Stage C tools are better. Twelve
is not merely expensive, it is out of reach from a five-row lock: measured
against a perfect board on its own frame, the beam found completions at row 10
and row 11 and **none at all** at row 12, fixed border or free. The default is
four laps at row 10; row 12 is Stage C's job, not a lap's. The
loop holds its depth and spends its time on coverage; Stage C runs once, at the
end. Both bounds are warnings, not refusals -- go shallow deliberately if you
want to; only a stop row outside 1..13 is rejected.

Nothing in the loop ranks, because there is nothing to rank -- every stage emits
exactly matched boards, so at equal depth they all score the same (a rows-`0..T`
board scores exactly `15(T+1) + 16T`). What thins the field is attrition, and
the per-lap counts the script prints are the real diagnostic: a lap that returns
what it was given means the neighbourhood is exhausted.

```bash
bash pipeline/run_pipeline_whirlpool.sh                  # beamer, then four laps
bash pipeline/run_pipeline_whirlpool.sh INPUT=champions.csv   # whirl boards you have
bash pipeline/run_pipeline_whirlpool.sh WHIRL_ROWS="10 10 10 10" BAND_ROW=5 POP=40
bash pipeline/run_pipeline_whirlpool.sh FIXED_BORDER=0        # the old free-border lap
```

`INPUT` skips the beamer and whirls boards you already have -- they need whole
rows `0..N` filled, since a board with a ragged top has nothing to turn. The
setting that decides how long a lap takes is `2 * POP * BT_LIMIT`, the number of
bands: each is a distinct locked set, so the finalizer rebuilds its reduced
database for every one (about 9 s at `BAND_ROW=5`). Raise `BAND_ROW` and that
database shrinks fast, at the cost of freeing less of the board per lap.

### random or annealed?

Stage A sizes the four border sides so the beamer's sweep actually covers its
own space -- worth real time when you intend to drill a *few* borders hard.
The random pipeline does the opposite: many hands, fresh borders, no
guarantees per border. For a farm that runs for days, random wins on throughput;
for a targeted attack on one promising border, anneal first.

### The farm, in one paragraph

Produce, then improve, then repeat. Four iterations grow brand-new boards from
a fresh border; the fifth stops producing and *resamples* the current champions
instead -- freeing five rows with the finalizer and refilling a border strip
with the roundhouse, alternating the rotation so the region a strip never
touches moves around the board. Everything worth keeping ends up in
`champions.csv` (best first, deduplicated, capped at `KEEP`), every new record
is copied to `records/` and never deleted, and `farm.log` gets one line per
iteration. Ctrl-C is safe at any point.

**Where the output goes.** Each iteration writes its whole output -- the tools'
own logs, `--verbose` telemetry and all -- to a log inside its run directory,
not to the farm's stdout. A record keeps that log next to the board, gzipped;
a failure keeps it under `failed/`, up to `FAILED_KEEP` of them; every other
iteration is deleted with its run directory. That is what makes a multi-day run
survivable: 117 test iterations left 100 KB behind, where the same output on
stdout runs to gigabytes a day. The farm's own stdout is one line per iteration,
carrying how many boards the phase produced -- a run that quietly produces
nothing, because every input contradicts the clue setting or a budget is too
small to reach the stop row, says `0 boards` instead of looking healthy.

**Borders.** `ANNEAL_EVERY` mixes the two sources: 0 runs every production
iteration from random borders, 4 anneals every fourth one. Random costs nothing
and gives the sweep more frames per hour; annealed spends minutes in Stage A
first and starts from stronger material. `ANNEAL_ROUNDS` and `ANNEAL_STEPS`
size those iterations only.

**Clues.** `CLUES=none|center|all`. Centre-only is the middle setting worth
having: the finalizer frees the centre cell on every resample, so holding it
costs nothing, while `all` also pins the four corners and constrains the
roundhouse's strips. Each setting gets its own database cache.

**Running unattended.** Ten consecutive failures stop the farm (`GIVE_UP_AFTER`)
rather than spin on a broken setup -- a dead iteration costs no time, so without
that brake a bad setting burns a core for days. `ortools` is checked before the
first iteration, since without it every production iteration would die in the
CP-SAT stages. Stale `run_*` directories from a killed farm are cleared at
startup.

The single most valuable setting is `DB_FILE`: without it, every production
iteration spends 2-3 minutes rebuilding the same 6.4 GB chain database. It
defaults to `farm/chain.db` and needs about 6.5 GB of free disk. An absolute
path puts it on a node-local disk, which is what you want on a cluster:
`DB_FILE=/tmp/E555.db`. Only the beamer can use it -- the finalizer and the
roundhouse build a database around the pieces each board locks, so there is
nothing shareable to cache.

**Settings the farm does not name** reach the pipeline through `PIPE_EXTRA`:
`PIPE_EXTRA="BEAM_STOP_ROW=12 TOP_N=40 BT_TIME=600"` is passed verbatim to every
production iteration.

### The other farm: `run_farm.py`

Two runners loop forever and answer different questions. `run_board_farm.sh`
drives `run_pipeline.sh`, so it inherits that chain and re-attacks its champions
indefinitely. `run_farm.py` runs **its own chain**, built around the measured
fact that shapes everything here: **no configuration of any tool in this repo
has ever emitted a complete row 12**. So it stops asking the beam for one and
hands the job to CP-SAT.

Eight stages, one tool call each, in `produce()` and `ender()`:

    0 annealer    every ANNEAL_EVERY-th iteration only; 0 = never (default)
    1 beamer      random or annealed borders, grow to row 11, emit all
    2 clean_csv   drop the near-duplicates the beam emits in hundreds
    3 topper      open rows 8..12 and close row 12
    4 roundhouse  width 3, forward then reverse, TIES refills each
    5 clean_csv   again, over the spirals and the boards they came from
    6 topper      open rows 10..15 and fill the top
    7 ender       the best ENDER_TOP, one pass                 -> good.csv
    8 ender       every ELITE_EVERY, the best of those, deep   -> elite.csv

**Boards graduate rather than being re-attacked.** A board's search history is
which file it is in — `boards.csv`, then `good.csv`, then `elite.csv`. Every
stage takes the top N of a ranked file, so "remove what we just took" is a
slice and no attempt counter is stored anywhere. `elite.csv` is the deliverable:
deeply searched, ranked, never touched again, safe to hand to other tools while
the farm keeps running.

**Stage 2 is there because siblings are not diversity.** Many of the beam's
boards are one board plus a different piece on the frontier: identical below
row 11. Stage 3 frees rows 8–12 outright, so a sibling pair presents the *same*
CP-SAT model — same locked floor, same free pool — and two slots buy one search.
Measured on a real sweep: **312 beamer boards carried only 126 distinct floors**,
and `clean_csv` dropped 79 of them as frontier twins.

**`spread()` picks stage 3's input, because ranking cannot.** Every row-11 board
scores *exactly* the same — 192 pieces, break-free, so 480 − 124 = 356 — and a
312-way tie means "the top 20" is really "the first config's first 20". Measured:

| picking 20 from the same 233 cleaned boards | configs | distinct floors |
|---|---|---|
| by rank, as a naive `[:20]` would | 1 | 13 |
| round-robin by config, one per floor | 4 | 20 |

Since rows 0–7 is the whole of stage 3's problem, that is 20 different searches
instead of 13, for the same money.

**Stage 3 is the one to understand.** `--band_depth D` counts inward from the top
edge, so the band is rows (16−D)…15, and `--locked_rows 3` locks 13–15 empty;
the solver's free range is rows **(16−D)…12**, and depth 8 opens rows 8–12.
Depth is the point: the pieces needed to close row 12 are usually already placed
in the core, and a shallow band could only draw on pieces still unplaced.
Measured on one row-11 board at depth 8, the topper closed row 12 completely,
taking 15 pieces from the unplaced pool and **lifting one out of row 11**.
Depth 10 was tried and is worse — 36% slower, slightly lower scores, and zero
optimal proofs where depth 8 gets 8 in 66.

**Stage 4 runs at width 3, to keep the row stage 3 built.** `--rounds 3
--rotate -1` keeps rows W…(15−W) × columns 0…(15−2W), so W=3 keeps rows 3–12 ×
columns 0–12 and frees the bottom three rows, the right three columns and rows
13–15. Wider cuts abandon row 12 entirely:

| W | keeps | row 12 |
|---|---|---|
| 3 | rows 3–12 × cols 0–12 | kept, except columns 13–15 |
| 4 | rows 4–11 × cols 0–11 | **freed** — the spiral tears out what stage 3 built |
| 5 | rows 5–10 × cols 0–10 | freed, and keeps two rows fewer still |

`--rotate -1` re-cuts the bottom band the beam fixed at row 0 and never
revisited, which is how a border piece buried low can come back up. `--ties N`
keeps N distinct refills per board instead of one; the tool drops a tie that
repeats another with a single frontier piece swapped, so they are real
alternatives.

**Two things about width 3 to know before reading its logs.** First, it keeps 13
of row 12's 16 cells, not all 16 — the right band is a vertical strip and
necessarily crosses row 12 at columns 13–15, and no width avoids that, since
freeing three sides always means two vertical strips. Second, `core_usable()`
requires the kept region to be placed **and break-free**, so a board is skipped
unless rows 3–12 are perfect. Measured on 22 real stage-3 outputs, every one
with a complete row 12: **20 were skipped**, the breaks sitting in row 12 (×17),
row 11 (×2) and row 9 (×1). The two that passed returned 196 and 169 placed
against parents of 208.

That is not a defect, it is the filter: stage 3 lands at 384–386 of 387, so the
stage only fires on a board that came out clean, and a skip costs a scan rather
than a search. `kept_spirals()` then drops any spiral that came back short, so
the pool only ever sees one that gained. Do **not** substitute
`--strip_width 0`: it picks the narrowest *usable* width per board, which on
these boards means W=4 or W=5, and two W=5 boards ran 600 s and 272 s
TRUNCATED — eating a 900 s budget for a worse result.

**Was the roundhouse worth moving earlier?** Measured, no. Run on all 312 row-11
boards *before* stage 3 it costs **1309 s** (1007 forward + 302 reverse, all
exhaustive proofs) and never loses a piece — but paired against the same boards
unspiralled, 16 lineages gave **1 win, 10 ties, 5 losses**. Stage 3 frees rows
8–12, so extra row-12 pieces go back in the pool and survive only as a hint.
It stays after stage 3, where its output is inherited.

**The two topper stages behave nothing alike, and their budgets say so.**
Measured over 24 solves of each at `--time_limit 90 --stall_time 30`:

| stage | time used | ended | mean gain |
|---|---|---|---|
| 3 (focused) | 35.8 s, **never** reached the limit | 29% `optimal` at 17.5 s, 71% stalled having last improved ~13 s | +9.3 |
| 6 (final) | 89.1 s of 90 | **88% cut off by the clock** | +61.6 |

Both stalls were then priced exactly, by running six boards with the watchdog
**off** and replaying the incumbent trace — the watchdog only stops the search,
it never changes it, so one trace prices every setting:

| stall | stage 3, 6 boards | breaks lost | stage 6, 6 boards | breaks lost |
|---|---|---|---|---|
| 10 s | 148 s | +8 | 444 s | +16 |
| 30 s | 337 s | +4 | 951 s | +8 |
| 45 s | 495 s | +3 | 1351 s | +3 |
| 60 s | 633 s | +2 | 1411 s | +3 |

Stage 3's improvements arrive in a burst — median gap **0.1 s**, all six first
incumbents at ~4.5 s — then stop; the late gains sit behind gaps of 22–85 s. So
`T1_STALL=10` buys the same result as 15, and it is not worth more because a
break won there does not survive: over 15 boards the stage-3 score and the final
score correlate at **r = −0.18**. Stage 6 is the opposite — median gap 0.7–2.2 s,
every board still improving when the 300 s cap cut it off, one at 298.4 s — so
`T2_STALL=45` is its knee, the same result as 60 for 60 s less, while 60 → 100
costs 130 s per break. (100 was also inert: no board had a gap over 96.7 s.)

**The CP-SAT stages are capped by board count, and must be.** The topper and the
ender take only `--time_limit`, which is per *solve* — unlike the C tools there
is no total `--wall_time` — so a stage costs (boards in) × (time each).
Measured: one 420 s beam emitted **425 boards**, and stage 3 was still on board
19 twenty minutes later, about **13 hours** for that one stage. The two caps cost
very differently: `TOP1` is ~25 s a board, `TOP2` ~250 s. Widen stage 3 freely;
widen stage 6 only if you have the hours.

**The ender's budget is per board, and it is a true wall clock.** An ender
stage costs (boards in) × `--board_time_limit` at worst -- every call it makes
for a board is inside that budget. It ends a board sooner only when the board
is solved, or -- with `--no-redive`, since a redive is random and never runs
out -- when every region of its plan is proven optimal.

**Budgets.** `--wall_time` covers the beamer's whole run, database build
included, so `BEAM` under about four minutes with no `DB` is spent entirely on
the build — the farm warns rather than letting you find out from a day of
`0 boards`. Set `DB` to an absolute path on node-local disk and the build happens
once. A slow disk is worse than none: measured at 5.9 MB/s the beamer sat in
`D` state at 98.8% iowait and never finished a config, where an in-memory build
ran fine.

**Unattended.** ortools is checked before iteration 1; `sh()` records every
tool's exit code, so a stage that dies does not discard what the stages before
it made; `GIVE_UP_AFTER` consecutive failures end the run (`0` never gives up);
files are written atomically; `SIGINT`/`SIGTERM` finish the current iteration and
exit 0. Per-iteration logs are kept only for records and failures, which is what
keeps a multi-day run to kilobytes.

## The jewel whirlpool: `run_whirlpool_jewels.sh`

This runner follows one beamer board s1 at a time under **one fixed frame**,
re-grows it from each of its other sides, and keeps the four boards that make
it, a **jewel**:

```
s1  beamer board, up to row BEAM_STOP_ROW, annealed bottom and left column
s2  lap 1: s1's left band (columns 0..K)       turned counter-clockwise, re-grown
s3  lap 2: s1's right band (columns 15-K..15)  turned clockwise, re-grown
s4  lap 3: s3's right band turned clockwise, or else s2's left band turned
           counter-clockwise: s1's top side is s4's bottom either way
```

All four hold the same complete 60-cell frame, and each of s1's sides is the
bottom of one of them, so no side of a jewel is left over from the beamer's
early guesses. s2 and s3 both keep a band of s1 itself, and s4 keeps one of
s1's top corners through its parent.

```bash
bash pipeline/run_whirlpool_jewels.sh DB_FILE=E555.db                  # an hour: all five clues, blocks frozen, K=3
bash pipeline/run_whirlpool_jewels.sh DB_FILE=E555.db K=4              # a wider band: more of s1 kept, fewer jewels
bash pipeline/run_whirlpool_jewels.sh DB_FILE=E555.db DIVE=1           # each jewel dived as it is found
bash pipeline/run_whirlpool_jewels.sh DB_FILE=E555.db FREEZE=corners   # centre block re-grown
bash pipeline/run_whirlpool_jewels.sh DB_FILE=E555.db BORDERS=random   # the beamer's sampled borders
bash pipeline/run_whirlpool_jewels.sh INPUT=boards.csv                 # whirl your own boards
```

**Choosing the s1 boards.** One produce call anneals a border and runs the
beamer on it for `BEAM_TIME`.
- **Many starts, few boards each.** The beam is moderate (`BEAM_WIDTH=10000`, 2 x width roots), so
  one start (a bottom and a left column) writes few boards and the call's
  boards come from many starts. `BEAM_BOARDS=100000` only protects the disk.
- **`BEAM_MIN_COL=2`** makes the beamer write only boards whose columns 1..2
  grow whole to row 14 against the annealed left column, which is much of what
  a lap-1 band needs. It does not test the right band or the top frame. A
  lower value filters less, 0 turns it off.
- **Distinct boards.** Boards that agree on the frame, both side bands' columns
  and the frozen blocks give the same bands, so one of each is kept.
- **`PER_FRAME=10`** boards are kept per frame, the most different in the side
  bands' columns (`E555_rank.py --group_box frame --per_group 10
  --group_diverse`).
- **The band test.** One backtracker call cuts the lap-1 bands of all of them.
  The boards that have a band are whirled, the most different first; the
  others are only counted in the log.
- **`QUEUE=30`** boards per border may reach a finalizer (both side bands
  exist); then the next border is annealed. A board that fails a band test
  costs about a second and does not count.

**One lap:**

1. *Close the band.* `E555_backtracker --stop_column K --with_frame` writes
   every exact filling of the band's columns and the frame (`--reverse` for a
   right band). Consecutive fillings differ in a few cells, so it writes
   5 x `BANDS` per board and `BANDS` (100) of them are kept. For lap 1 the
   choice is by what lap 2 starts from, the band's blocks and left frame: as
   many distinct starts as there are, an equal share of bands each
   (`E555_rank.py --group_box --group_diverse`). The lap-1 band fixes the frame
   and the five blocks for every later lap, so its blocks decide whether the
   right band can close. Later bands are chosen by their own columns. With the blocks frozen, it fills the
   five 2x2 clue blocks too. Each filling closes a top corner block:
   - above `BEAM_STOP_ROW` for laps 1 and 2;
   - above `FIN_STOP_ROW` for lap 3.

   The other inner columns are cleared and lend their pieces. A board whose
   corner cannot close writes no band.
2. *Turn* it with `E555_rotate.py`, so that the band becomes rows 0..K.
3. *Re-grow* it to `FIN_STOP_ROW` with `E555_finalizer --finalize_from K
   --backtrack_row K --keep_ring`. This is an exhaustive search from the lock,
   with the frame held in place.
   - `--keep_ids` names each board `<its band>.<n>`, and the same naming for
     bands and paired bands traces a jewel back to s1.
   - `--max_per_line` gives each band an equal share of `FIN_BOARDS`.

Each lap tries up to `LAP_TRIES` groups of `BANDS_GROWN` bands (3 x 16 = 48
bands, one finalizer call of up to `LAP_TIME` per group), the most different
in the band's columns first (`E555_rank.py --diverse --diversity_box`). A group
that re-grows goes on to the next lap; if that lap fails, the next group is
tried. The search is depth-first: the first s4 ends the board.

The regions the tools are asked about are 16x16 mask files in `RUN_DIR/masks`:
`E555_rank.py` groups, compares and tests boards on them (`--group_box`,
`--diversity_box`, `--complete`) and `E555_diver --holes MASK --end_dive 0`
cuts boards to them.

**s1's two side bands** share only the frame and the clue blocks.
- Lap 2's bands are cut from s1 with a lap-1 band's frame left of column K+1,
  and build the rest of the frame themselves, so a lap-1 band pairs with every
  lap-2 band of its start.
- Either band may take a piece that s1 holds in its lower rows, or one the
  other band uses. A board holds each piece once, so the s1 written to
  `jewels.csv` leaves such a cell open.

**Borders.** Each produce call starts from a fresh border.
- `BORDERS=anneal` (the default) runs Stage A with `--double_decker DD_SIDES`
  and sorts the borders by `Score_dd`. The defaults (`DD_SIDES=ALL`, no
  reserve, 24 restarts of 40k steps, ~2.5 min on 4 cores) maximize the number
  of ways the two outer rings can be filled on all four sides, counted over
  every free inner piece: ~6e6 layouts a side on a typical border, ~1.4e7 on
  the best of 24. `DD_RESERVE=K` (12..32) counts each side from K named pieces
  instead and marks them; the beamer then spends the TOP ones last
  (`RESERVE_F`, `--lambda_reserve`).
- With `CLUES=all`, a 1 s beamer probe (`--lambda_corners`) reads, for each clue
  orientation, the exact catalog of top-left and top-right corner blocks the
  border allows.
- The border used is the best whose two catalogs are both non-empty in some
  orientation. The beam runs pinned (`--pin_clue`) in those orientations only,
  and spends the TOP reserve last (`--lambda_reserve`).
- A rotations file gives its next row to each call instead, and `random` uses
  the beamer's `--random_edges`.
- Every border used is appended to `RUN_DIR/borders.csv`, so a later run can
  reuse them (`BORDERS=w1/borders.csv`).

**Clues.** Every tool holds all five clues on their cells through every lap
(`CLUES=all`, the default; `center`, `none`).
- **`FREEZE=1`** (the default) also holds the five 2x2 clue blocks
  (`--with_clue_regions`, `--freeze_clues`). A jewel's boards then share the
  frame, the 20 block pieces and the clues.
- **A frozen lap** re-grows to `FIN_STOP_ROW=8` by default. `auto` is 11-K,
  the rows the frozen centre block leaves it (8 at `K=3`).
- **`FREEZE=corners`** holds only the four corner blocks.
- **Database.** A clued run keeps its own database cache (`E555.db.center`,
  `E555.db.all`).

**Choosing K and the stop row.**
- **K.** A wider band keeps more of s1, but leaves each lap fewer rows and a
  bigger corner to close. With the blocks frozen, `K=3` finds jewels steadily,
  while at `K=4` most boards stop at lap 2.
- **The stop row.** The side bands close their corners against s1's own rows,
  so a lower beamer stop row leaves the corners more pieces. The default is
  `BEAM_STOP_ROW=9`; 8 closes more corners and hands the laps a shorter s1.
  The finalizer stops at row 8: a lower row re-grows more boards, and the
  jewels are that much shorter.
- **The beamer** runs 10000 wide with `BEAM_OPTS` (`--beam_expand 1
  --lambda_J 2 --lambda_Mahalanobis 2 --bc_window 7,7 --pool_factor 64
  --backtrack_row_factor 2`) and tries 50 left columns per bottom; the
  finalizer's `--beam_width` is `FIN_WIDTH=100000`. A band gets 30 s
  (`BAND_TIME`) and a lap grows 16 at a time (`BANDS_GROWN`).

**Dives (`DIVE=1`).** `E555_diver` finishes each jewel's four boards as soon as
the jewel is found:
- each board gets `DIVE_DIVES` dives and `DIVE_POLISH` polish rounds
  (`DIVE_COPIES` copies). s1 is dived from the beamer board with the jewel's
  frame and top corner clues added, not from the s1 of `jewels.csv` with its
  open cells;
- then `DIVE_REOPEN` seconds of re-dives (`--reopen`, never worse) of the
  rows the dive filled. The frame and the frozen blocks never move, so a
  dived board still holds its jewel's;
- each board's best goes to `dived.csv`, and the 20 best of the run to
  `best.csv`;
- the scores are added to the jewel's line in `jewels.log`.

The defaults are past the point where more work pays. On real K=3 jewels,
the boards reach 453-456, and ten times the fresh dives gains less than one
edge.

**Output (in `RUN_DIR`):**

| file | what |
|---|---|
| `jewels.csv` | each jewel's four boards, ids `b<board>_s1` .. `_s4` |
| `jewels.log` | per jewel: `from=s3\|s2` (s4's parent) and `shared=a/b/c/d`, the interior cells s1 shares with s2 and with s3, s4 with its parent, and s1 with s4; the dive scores |
| `run.log` | one line per board; it names the lap that stopped the board, and why |
| `borders.csv` | every border used |

On a big machine, run several copies, each with its own `RUN_DIR`; every run
draws its own seed. The copies share one `DB_FILE` through the page cache,
which the script fills with one sequential read before the first produce.

## The halo: `run_halo.sh`

A loop until `TOTAL_TIME` is spent. The beam grows boards to row 12 with the
top-right quadrant left open, writes the perfect ones and, by default, the ones
whose stop row has exactly one break, and every board is completed by diver
dives. The best few of each round get a short polish.

| step | tool | what it does |
|---|---|---|
| A | `E555_beamer --random_edges --backtrack_unlock_right HALO,HALO_ROW` | up to `SAMPLES` bottoms x `COLUMNS` left columns, a beam `BEAM_WIDTH` wide to `BACKTRACK_ROW` (7), exhaustive to `STOP_ROW` (12). With `3,8`, rows 0-7 stay whole and rows 8-12 are searched over columns 0-12, so the band is the right 3 columns from row 8 up plus the top rows, and no piece the beam placed is given back. `INCOMPLETE_TOP=1` adds `--incomplete_top`: one-break stop rows too. It stops at `BOARDS` perfect boards (`--max_emitted`), and `PARTIAL_BOARDS` caps the one-break ones (`--max_partials`); `KEEP_BEAM=1` appends them all, as written, to `RUN_DIR/beam.csv.gz` |
| B | `E555_diver --end_dive DIVES --end_polish DIVE_POLISH` | every board completed, about 0.1 s a board on 4 threads; one-break boards are named `<id>_p`, and `halo.log` gives each kind's mean and best (`fill_mean`, `fill_p_mean`, ...) |
| C | `E555_diver --reopen auto`, `E555_rank.py` | the `POLISH_TOP` (4) best complete boards of the round polished `POLISH_TIME` (5) seconds each; `complete.csv` keeps the `COMPLETE_KEEP` best complete boards, `best.csv` the `BEST_KEEP` best of every fill |

```bash
bash pipeline/run_halo.sh                                     # four hours, every core
bash pipeline/run_halo.sh HALO=2 HALO_ROW=0                   # the old L band: right 2 columns of every row
bash pipeline/run_halo.sh INCOMPLETE_TOP=0 EXHAUST_BORDER=1   # perfect boards only, a frame colour used up
bash pipeline/run_halo.sh TOTAL_TIME=2d DB_FILE=/tmp/E555.db  # a shared database cache
zcat halo_out/beam.csv.gz > beam.csv                          # the beam's boards, for any tool
```

- **The band.** `HALO_ROW` empty means the beamer's default, `BACKTRACK_ROW + 1`;
  0 unlocks every row, the bottom one included (PROJECT_E555.md 5.9).
- **The beam writes what B takes.** `SAMPLES` x `COLUMNS` is only an upper
  bound: a configuration gives ~5000 perfect and ~67000 one-break boards, so a
  round's boards come from the best-ranked roots of its first configuration,
  and the next round draws new ones. `beam.csv.gz` keeps them all.
- **Used-up colours.** `EXHAUST_INNER=N` (`--exhaust_inner_color`),
  `EXHAUST_BORDER=1` (`--exhaust_border_color`) and `BLACKWOOD=1`
  (`--blackwood`) shape the beam as in the beamer (PROJECT_E555.md 5.3, 5.9).
- **Clues.** `CLUES=center` or `none`: the dives do not put corner clues back.
- **Rounds.** The beam, the dives and the polish stop cleanly before
  `TOTAL_TIME` ends, and Ctrl-C does the same. A rerun with the same `RUN_DIR`
  goes on with its round count, `complete.csv`, `best.csv` and `beam.csv.gz`.
  `TOTAL_TIME` and `BEAM_WALL` take seconds or `90m`, `4h`, `2d`.
- **The database.** Each round reads `DB_FILE` before its beam: ~1 s when it
  is in the page cache, ~20 s when it is not. Out of the cache, the beamer's
  memory-mapped lookups wait on the disk, and one configuration took 6 minutes
  instead of 8 s.

**Measured** (4 threads, the defaults with `CLUES=none`, 12 minutes, 7 rounds of
~85 s: beam ~13 s, dives ~50 s, polish ~20 s):

| boards | per round | dived mean | best of a round |
|---|---|---|---|
| perfect | 403-753 | 455.6-456.4 (456.0) | 459-461 |
| one-break | 400 | 454.3-455.7 (454.8) | 457-459 |

The 5 s polish improved 4 of 28 boards, by 5 edges in all; one of them became
the run's best, 460 -> 462.

### Earlier settings

Before the unlock row, the band was the right `HALO` columns of every row
(`HALO_ROW=0` now), from backtrack row 8 (`HALO=2`) or 10 (`HALO=3`), and the
fill could also lift a halo ring around the core first (`LIFT`) or use a
frontier ratchet instead of dives (`FILL=ratchet`). Both lost to plain dives on
the same boards and were removed, on these measurements. The ring masks are
still in `data/holes_halo<HALO>.csv`.

Measured (4 threads, `CLUES=center`, width 10000). Boards the beam writes
per configuration, at stop row 12 (~8 s a configuration):

| `HALO`, backtrack row | boards |
|---|---|
| 2, 8 | ~320 (217-419) |
| 2, 9 | ~20 |
| 2, 10 or 11 | 0-1 |
| 3, 9 | ~7000 |
| 3, 10 | ~80 (20-195) |
| 3, 11 | 0 |

At stop row 11 (`HALO=3`), backtrack row 10 wrote ~1000 boards a configuration
and row 9 36k-91k. Stop row 13 (`HALO=2`, backtrack row 6, 24 threads) wrote
57 boards in 20 minutes: 193G nodes, of which 926M partials reached row 11,
3.7M row 12 and 57 row 13, about 2000 times the beam time a board of stop row 12.

What to lift, on 405 boards of one stop-row-12 beam (`HALO=2`), each dived with
5000 dives and 2000 polish rounds:

| lifted before the dives | mean | max | boards >= 455 |
|---|---|---|---|
| nothing (`LIFT=none`) | 453.7 | 458 | 117 |
| the frame's bottom row and left column | 453.3 | 458 | 81 |
| rows 0-1 | 453.0 | 458 | 69 |
| columns 0-1 | 452.9 | 458 | 68 |
| the halo (`LIFT=halo`) | 450.2 | 457 | 11 |

- **The lift costs edges.** Board by board, the halo lift lost on 371 of 405
  (tied 23), by 3.5 on average: the beam's bottom rows and left columns are
  better than what the dives rebuild there. The 8 best of each polished for
  25 s: 457.6 unlifted, 457.1 lifted, both reaching 459. At stop row 11
  (`HALO=3`, 8 boards) the dives and polish reached 451.9 unlifted and 442.4
  lifted.

The frontier ratchet (`FILL=ratchet`) on 12 of the same boards, the halo lifted:

| settings | s for 12 boards | complete | mean (max) | after a 25 s polish |
|---|---|---|---|---|
| `--breaks 16`, 1e6 nodes, 32 rollouts | 10 | 0 | 184 placed | - |
| `--breaks 16`, no cuts (`--no_colour_count --no_hall`), 250 rollouts | 87 | 0 | 187 placed | - |
| `--breaks 64`, 1e6 nodes, 32 rollouts | 15 | 12 | 442.0 (447) | 447.8 (456) |
| `--breaks 64`, 1e6 nodes, 250 rollouts | 123 | 12 | 443.4 (448) | 447.5 (454) |
| diver dives instead, halo lifted | 2 | 12 | 451.5 (453) | 453.3 (457) |

- **The halo needs 32-41 breaks.** Under 16 or 20 none completes: the ratchet
  stops at "budget spent" or, with its cuts, at "no candidate passes the cuts",
  around 185 of 256 placed. At 64 every board completes; 80 changes nothing.
- **The cuts and the node cap change nothing at 64:** the same boards with or
  without `--edge_supply`, `--no_colour_count --no_hall` or `--ratchet_nodes 0`.
  At 16 the cuts end a board earlier, as they should.
- **Rollouts are the ratchet's time.** 250 instead of 32 took 8 times as long for
  +1.4 raw and nothing after the polish.
- **The ratchet's partials finish worse than the bare core.** 500 ratchet
  partials of a 53-hour `BREAKS=16` run, stop row 13, dived as they were:
  446.1 mean; the same boards with the halo lifted again and dived: 453.8, max
  460. The breaks it commits early cost about 8 edges.
- Earlier, at 1e6 nodes on ~34 boards each: `--breaks 20` placed 167-225 of 256
  (mean 180-184) in 4.3-6.9 s a board on one thread, and `--breaks 64` completed
  at 431-446 (mean 436.2-439.3) in 6.1-9.1 s, `HALO=2` about 2.6 edges above
  `HALO=3`. The ratchet writes byte-identical boards at 1 and 4 threads.
- **No screen.** Dive scores do not rank these boards. Two runs of one screen
  (backtracker stuck dives or diver dives, 300-1000 a board) agree at Spearman
  +0.02 to +0.12, so the beam's boards are not screened.
- A round on 4 threads, `BOARDS=60`, `LIFT=both`: the beam 13-17 s (63 and 150
  boards), the dives 15-35 s, unlifted mean 454.0-454.1 against 450.3-452.1
  lifted.

## Annealed bottoms, screened: `run_anneal_finalize.sh`

Being tried. A loop of iterations, until `ITERATIONS` are done or `TOTAL_TIME`
is spent; no chain database file is needed. It is built to find rare high
boards: row-11 boards are cheap, so it makes many, ranks them with a cheap dive
and spends the expensive finish only on the best.

| step | tool | what it does |
|---|---|---|
| A | `E555_edge_annealer.py --double_decker ALL` | `FRAMES` frames (half the threads, at least 4), each with a witness board: the frame plus the second ring, every edge matched; each witness turned 0/90/180/270 degrees |
| F | `E555_rotate.py`, `E555_finalizer --free_edges` | every turn: rows 0-1 locked, every edge above freed; `COLUMNS` (24) left columns sampled, `COLUMN_TIME` (2) s each: a beam `WIDTH` (20000) wide to row `BACKTRACK` (5), then every board a root of the exhaustive search to `STOP` (11); at most `PER_TURN` (200) boards a turn |
| S | `E555_diver` | every row-11 board dived `SCREEN_DIVES` (2000) times |
| D | `E555_diver` | the best `FINISH_PCT` (10) % by screen score: `DIVES` (100000) dives and `DIVE_POLISH` (200000) polish rounds fill rows 12-15 |
| | `E555_rank.py` | everything into `best.csv` (`BEST_KEEP`); one above `RECORD` (465) is announced |

A finished board is named `<witness>_t<degrees>_<n>`. `RUN_DIR`
(`anneal_finalize_out`) holds `best.csv`, `finished.csv.gz` (every finished
board), `witnesses.csv`, `run.log` (one line per iteration: stage times,
boards, the finished mean and the counts of the three best scores) and
`logs/`. A rerun with the same `RUN_DIR` goes on with its iteration count; a
new iteration starts only when the time left covers the last one.

Why this shape (4 threads; the same 16 frame turns where compared):

- Holding more of the annealer's frame finishes lower. After dives: its top
  rows 14-15 locked, 454.7-455.6 a board (and far fewer boards reach row 10);
  its sides kept in their annealed order, 457.3-458.3; only rows 0-1 kept,
  every edge above free, 459.1.
- A board's score is set by its rows up to the stop row: CP-SAT on the open
  rows found nothing the dives had missed. Row-11 boards finish about one edge
  higher than row-10 boards; row 12 was out of reach in a minute per turn.
- Neither `Score_dd`, nor dives of the witness, nor a turn's first boards
  predict which frame or turn finishes best, so every turn is searched and the
  screen picks the boards.
- On 640 row-11 boards, the 2000-dive screen ranks them for the finish with
  Spearman 0.42; finishing its top 10 % caught 10 of the 21 boards at 461 or
  more for 15 % of the cost of finishing all. Of the finish budgets 30k/60k,
  100k/200k and 300k/600k, the middle one gives the most 461s and 462s per hour.
- `E555_diver --reopen top:5` (rows 11-15 re-dived, never worse) gains half an
  edge on boards finished with 10k dives, but on the 96 best boards of a run
  finished with 100k it improved one, by one edge: the finish leaves nothing
  for it.

Measured (2 h, 4 threads, `RNG_SEED=100`): 6 iterations of about 19 min
(A 30 s, F 6-7 min, S 2 min, D 9-10 min), each 3200 row-11 boards and 320
finished, mean 459.6. Distinct boards in `best.csv`: 2 at 463, 26 at 462, 243 at
461. CP-SAT on rows 11-15 of the five best (300 s each) improved none.

**Probably a dead end.** Frames annealed 1000 steps instead of 40000 (`Score_dd`
about 14.9 instead of 16.1) finished the same: on seeds 100-101, 480 boards at
mean 459.6, 12.5 % at 461 or more, 1.25 % at 462 or more, against 459.6, 12.5 %
and 1.4 % from the annealed frames. So the annealing buys nothing here: its frames
only supply valid two-row strips. `run_cycles.sh` does the same thing (cheap
row-11 boards, a screen, a finish for the best) with the chain database's beam on
random borders, and its recorded cycles on 4 cores did better: a best of 464 in 4
of 40 cycles and 463 in 26, against 463 in 2 of 6 iterations here and never 464
(different machines, and `run_cycles.sh` adds a probe stage). This runner's only
advantage is that it needs no chain database; for record hunting, run
`run_cycles.sh`.

## The topper sweep

One script, `topper_sweep.sh`, drives `E555_topper.py` through a list of passes.
A pass is `run_pass SIDE WINDOW LOCKED` -- which border band opens, how deep it
is, and how many of its outermost rows to **unset and hold empty**. `PRESET`
names a plan; each plan is a handful of literal `run_pass` lines near the bottom
of the script, so a new one is written by copying six lines rather than by
learning a syntax:

| `PRESET` | plan | when |
|---|---|---|
| `safe` | `T 5 0`, then `TR TL TB R L B` at `3 0` | a board filled to row 11. Nothing is ever unset, so no pass can make the board worse. Start here |
| `window` | `T 8 3`, `T 6 2`, `T 5 1`, `T 4 0`, then `TR 4 0` and `L 4 0` | a window sliding up the board, then two clean-ups on borders it never reached; what `run_pipeline.sh` stage 5 runs |
| `deep` | every side as a pair -- a wide pass with its outer band emptied, then a narrow pass that refills it | when the safe sweep has run out of moves and you will spend breaks to buy freedom |
| `closeT` `closeB` `closeR` `closeL` | `X 6 2` then `X 4 0` on the named side | closing a hole that sits against one border -- an `E555_roundhouse` `miss0` board, or any partial whose breaks are all on one side |

```bash
bash pipeline/topper_sweep.sh INPUT=boards.csv PRESET=safe
bash pipeline/topper_sweep.sh INPUT=boards.csv PRESET=closeT OUT=closed.csv
bash pipeline/topper_sweep.sh INPUT=boards.csv PRESET=deep MAX_TIME=3600
```

`FIRST_ROW`/`NUM_ROWS` cut this run's slice of `INPUT`, so several runs can
share one file. The script knows nothing about schedulers: under a Slurm array,
pass `FIRST_ROW=$((SLURM_ARRAY_TASK_ID * NUM_ROWS))` from the submit script.

`LOCKED > 0` is what makes the deep plans work, and it is worth being clear
about: it does not merely freeze those cells, it **unsets** them, lifting their
pieces back into the pool. The solver then rebuilds the inner part of the window
with more material than cells -- that is how you reach pieces buried in the core
-- and it hands back a board with a hole and a *higher* break count. A later
`LOCKED=0` pass fills the hole and the count comes down.

So the passes group themselves: everything up to and including the next
`LOCKED=0` pass is one group, and the sweep prunes only at the end of a group --
ranking what came out together with the board that went in, so a group that runs
out of time can never leave the board worse than it found it.

### Closing a roundhouse partial

The `close*` presets are the two-pass pair aimed at `E555_roundhouse` output:
boards that are break-free with one rectangular hole, which is the easiest thing
CP-SAT is ever handed. Pick the letter for the side the hole touches -- the
roundhouse leaves it in the band of its LAST round:

| roundhouse | hole | preset |
|---|---|---|
| `--rotate 1` (its default) | bottom | `closeB` |
| `--rotate 2` | right | `closeR` |
| `--rotate 3` (= `-1`) | top | `closeT` |
| `--rotate 0` | left | `closeL` |

```bash
bash pipeline/topper_sweep.sh INPUT=round_out/strip.csv PRESET=closeB
```

Read the depth off the roundhouse's `[board]` line (`pieces=192->196`: 60
cells empty; the viewer shows where): a run that stalls a round early leaves
part of a second band empty as well, and measured `--rotate 1` holes reached
rows 0..8, which needs a wider plan than the preset's, e.g.
`PLAN="B:9:3 B:7:0"`. The last `LOCKED=0` pass must open **every** empty cell:
unplaced pieces join the solver's pool whether or not their cell is open, so a
window that misses part of the hole wastes the pass.

Measured on a real board (196/256 placed, 60-cell hole, from a 455/480 input):
one 4-deep pass reaches 26 breaks with a broken border and damage across five
rows; the pair reaches the same 26 breaks with the border intact and the damage
folded into three. The L-shaped bands are *worse* here -- `TL` at 4 deep opens
~112 cells, CP-SAT does not converge, and the same board came out at 49 breaks.
Open one side.

## Fixing the Eternity II clue pieces

Every runner takes **`CLUES=1`**, which passes `--clue_center --clue_corners`
to every stage that supports them. It is off by default and changes nothing when
unset. `run_pipeline.sh` and the farm also take **`CLUES=center`**, which holds
the centre clue alone -- the corners are what constrain the border search
hardest, so centre-only is the setting to reach for when `all` starves a run of
borders. `none` and `all` spell out `0` and `1`; all four are accepted.

```bash
bash pipeline/run_pipeline.sh BORDERS=random CLUES=1
bash pipeline/run_pipeline.sh BORDERS=random CLUES=center
bash pipeline/topper_sweep.sh INPUT=board.csv PRESET=window CLUES=1
```

It is one switch per run, not per stage, on purpose: a clue held by the beamer
and then dropped by the finalizer is no better than never holding it, and that
is exactly what happened before -- `FIN_FROM` sits five rows below the beam's
stop row, so the finalizer frees the centre clue's row on every run. The farm passes `CLUES`
down to the production pipeline it drives.

Two consequences worth knowing:

* **The chain database differs.** A clued run excludes the clue pieces from the
  chains, so its cache is not interchangeable with a normal one -- the beamer
  reads the exclusion set out of the cache header and rebuilds when it does not
  match, rather than returning wrong chains. The farm gives each setting its own
  file, `$DB.center` and `$DB.all` (`run_farm.py`) or `$DB_FILE.center` and
  `$DB_FILE.all` (the bash farm), so switching `CLUES` between runs does not
  throw the other cache away. The other runners take the path as you give it,
  so name it yourself if you toggle clues with one of those.
* **A clued whirlpool band costs up to 4x.** A band cut at `BAND_ROW=5` carries
  no clue -- the centre one sits on row 7 or 8 -- so the finalizer has no
  orientation to read and *chooses* instead, searching the band once per
  orientation the band does not already contradict. Four passes over one shared
  database; pass `--clue_orient N` to the finalizer to pin it to one.
* **The backtracker stage is not clue-aware.** It only moves pieces in cells
  named by `$HOLES`, but the shipped masks do free clue cells
  (`holes_open_border_TR.csv`, the default, frees the one at row 13 col 13), so
  the last stage can still displace a clue. Check with the ranker's `clues`
  column, which counts how many of the five a board still holds:

```bash
python3 tools/E555_rank.py pipeline_out/FINAL_best.csv --sort clues,score --no_id
```

## Reading the output

Every stage writes the same canonical CSV, so any file here can be fed back into
any tool -- including the one that produced it.

```bash
python3 tools/E555_rank.py pipeline_out/FINAL_best.csv --seed_file data/seed_Edge5.txt
python3 tools/E555_viewer.py pipeline_out/FINAL_best.csv --seed_file data/seed_Edge5.txt
```

A stage that emits nothing is usually telling you something true about the
board, not failing: the beamer going extinct proves that border is dead below
the current row, and the roundhouse refusing every strip start is a proof about
that board delivered in milliseconds. The runners detect both, say so, and carry
the previous stage's boards forward.

## Slurm

The runners are plain bash. One wrapper runs any of them as a batch job:

```bash
sbatch pipeline/slurm_wrapper.sh pipeline/run_pipeline.sh THREADS=8 RUN_DIR=run1
sbatch --cpus-per-task=32 --mem=64G pipeline/slurm_wrapper.sh \
       pipeline/run_pipeline_whirlpool.sh THREADS=32
sbatch --array=0-9 pipeline/slurm_wrapper.sh \
       pipeline/topper_sweep.sh INPUT=boards.csv NUM_ROWS=500
```

Anything passed to `sbatch` overrides the wrapper's own `#SBATCH` defaults. For
the array case the sweep needs its slice, so give it one in the submit script
rather than expecting it to read the scheduler's environment itself.
