# Post-processing the boards of the Slurm beamer loop

*Tests of 2026-12-28 on one 5.5-hour run of `pipeline/slurm_beamer_array.sh` (4 threads), with
the beamer defaults of that day.*

## At a glance

| # | Action | Why | Status |
|---|---|---|---|
| 1 | Dive, walk and reflow every fill the beam gives, with no time share | 42% of the fills were never dived; all elites came from dived ones | **done** in the script |
| 2 | Polish with `--polish_top 8` instead of 32 | 13-24% more boards at 461-462 for the same time | **done** in the script |
| 3 | Reflow the dived elites too, not only the 247-piece fills | 1 in 40 elites gave a 248; no 247 fill did | **done** in the script |
| 4 | Give the 247-piece fills a second, heavier dive | a 247 fill is 13 times more likely to give a 463 | proposed (5.1) |
| 5 | After a long run: re-dive the 464+, reflow them, prove the 248s | sections 3.4-3.5 | commands in section 6 |
| 6 | Leave the 463s alone | they already had the polish and the walk | -- |

No 466 and no 249 turned up. Measured, and proposed for these boards: the topper's new
`--pull_to` (section 5.2) and `centre_bound.py`, a CP-SAT bound on the open block (5.3).

## 1. The run and the board layout

The run: 5 rounds; 84,741 *fills* (beamer boards whose open centre is filled with 246 or more
pieces and no break); 137 complete *elites* (boards with at least 463 of the 480 edges, one of
them 465) and 9 break-free boards with 248 pieces.

Every board has the same layout (rows bottom-up, as in all E555 tools):

```
row    col  0  1  2  3  4  5  6  7  8  9 10 11 12 13 14 15
 15         S  S  S  C  C  C  C  T  T  C  C  C  C  S  S  S    <- top border
 14         S  S  S  C  C  C  C  C  C  C  C  C  C  S  S  S
 13         S  S  S  C  C  C  C  C  C  C  C  C  C  S  S  S
 12         S  S  S  C  C  C  C  C  C  C  C  C  C  S  S  S
 11         S  S  S  C  C  C  C  C  C  C  C  C  C  S  S  S
 10         B  B  B  B  B  B  B  B  B  B  B  B  B  B  B  B
  .         .  (rows 1-9 the same)                      .
  0         B  B  B  B  B  B  B  B  B  B  B  B  B  B  B  B    <- bottom border

B  body: rows 0-10, grown by the beam (--stop_row 10)
S  sideburns: columns 0-2 and 13-15, completed up to row 15 (--sideburns 3)
C  centre block: 50 cells, filled by the beamer's --solid search, then by the dives
T  the two cells --pull_to top_centre aims at (row 15, columns 7-8)
```

On the 137 elites, 77% of the breaks lie between two block cells, 17% between the block and
its rim (row 10, columns 2 and 13), and 7% elsewhere: 1.1 breaks per board outside the
block and its rim. The 8 empty cells of the 248s are in the block too.

**Board ids** name their family: `j0t0r2_rndb1l4_s246_s247` is job 0, task 0, round 2,
random-edge configuration with bottom 1 and left column 4; the beamer's fill had 246 pieces,
and the diver's solid step raised it to 247 before diving. A *family* is the id up to the
second `_` (one configuration of one round).

## 2. The tools and what each does here

| Tool | What it does | How it was used |
|---|---|---|
| `bin/E555_beamer` | Grows boards row by row; `--sideburns 3` completes the side columns; `--solid M` fills the open block without breaks and writes the fills with `>= --solid_min` pieces | Step 1 of the script; one fresh 12-minute round for the tests |
| `bin/E555_diver` | Finishes boards. `--solid M`: re-fills the open cells without breaks (M dives). `--end_dive M`: completes each board by M random greedy dives, then polishes the best (below) | Step 2 of the script, and the dive tests |
| `bin/E555_diver --local_search all` | Walks from a complete board, any piece may move; the board written is never worse | The script's walk; elite tests |
| `bin/E555_diver --reopen SPEC` | Lifts a band of a complete board (`auto`: the side with most damage, up to 5 rows; `box:R0-R1,C0-C1`: a rectangle) and re-dives it; never worse | Elite tests |
| `examples/11_diver_reopen.sh` | Runs `--reopen` or `--local_search` one board at a time, each with its own clock (`SECONDS_PER_BOARD`) | Elite tests; step 3 of section 6 |
| `bin/E555_reflow` | Places as many pieces as it can without a break, lifting broken pieces first; `--max_empty 8` writes only boards with 248 or more | Step 3 of the script, and the reflow tests |
| `src/C_tail/E555_topper.py --solid` | CP-SAT: the most break-free pieces in the open cells (empty cells, broken joints, plus `--halo D` layers of their neighbours). With `--solid_min K`, INFEASIBLE proves that no fill of that region reaches K | The 249 proofs |
| `src/C_tail/E555_topper.py` (default) | CP-SAT: the fewest breaks in a region (`--holes` mask), herding them to a target | `--pull_to` test |
| `tools/E555_rank.py` | Sorts, de-duplicates (`--unique`) and filters board files | Merging and ranking |
| `centre_bound.py` (this folder) | CP-SAT on the centre block with the rest fixed: a better board, a proof of optimality, or an upper bound | The 466 question |

**How a dive is spent.** Per board, stage 1 runs M/10 + 20 dives. Stage 2 gives the rest of
the M dives (steered by what the best stage-1 dives share) only to boards whose stage-1 best
is at least `--emit_score` - 4. Polish then runs on boards within 6 of `--emit_score`. It
keeps the K best distinct dives (`--polish_top K`), hill-climbs them, and starts K/2 walks
that share `--end_polish R` rounds of swaps.

## 3. What the tests found

### 3.1 The dives covered only 58% of the fills

The dive step stopped on its wall time in every round: 48,868 of 84,741 fills were dived. Fills
are written one configuration at a time, so whole configurations at the end of each round were
never dived. Of 65 configurations, 33 were dived in full and the rest in part or not at all.
All 137 elites came from the 33.

### 3.2 Dive settings

The same 1,616 fresh fills (3 configurations) for each setting; boards found at each score:

| `E555_diver --solid 500 --end_dive 2000` plus | time per fill | >= 461 | >= 462 | >= 463 |
|---|---|---|---|---|
| `--end_polish 10000 --polish_top 32 --emit_score 461` (the run) | 0.126 s | 195 | 37 | 3 |
| `--end_polish 10000 --polish_top 8 --emit_score 461` | 0.125 s | **221** | **46** | 3 |
| `--end_polish 2000 --polish_top 32 --emit_score 461` | 0.027 s | 81 | 16 | 1 |
| `--end_polish 2000 --polish_top 32 --emit_score 459` | 0.025 s | 82 | 17 | 1 |
| `--end_polish 10000 --polish_top 32 --emit_score 455` | -- | 194 | 38 | 3 |

- **Polish takes 98% of the dive time.** The walks share the R rounds, so 4 walks
  (`--polish_top 8`) cost what 16 cost, and each goes further.
- **`--emit_score 461` loses nothing.** At 455 every board is polished, and no more boards
  were found.
- **A light polish is false economy.** Per second of diving it finds twice as many 462s, but a
  fill costs the beam far more than its dive. Per hour of the whole round, the full polish on
  every fill gives about twice as many.
- The times are from this test machine; only their ratios matter. The run's own machine dived
  at 0.056 s a fill.

### 3.3 The reflow

| Reflow input (`--clue_center --ties 1`) | time per board | reached 248 |
|---|---|---|
| 1,394 fills of 247 (the run's logs) | 1.7 s | 6 |
| 20 fresh fills of 247 | 2 s / 10 s / 10 s with twins | 0 / 0 / 0 |
| 64 fresh fills of 246 | 2 s | 0 (2 reached 247) |
| the 40 best elites (463-465) | 5 s | **1** |

More time and twins do not raise a 247 fill. The elites are better inputs, because the dives
have already moved their pieces around the block. The new 248,
`j0t0r2_rndb1l4_s247_s247_3f8_1`, comes from a sibling of the 465.

### 3.4 Finishing the best boards

The 8 boards at 464-465, 10 s each, three ways:

| method | boards improved |
|---|---|
| `--reopen auto` (copies 8, 1000 dives, 10000 polish rounds) | 1 (464 -> 465) |
| `--reopen box:11-15,3-12` (the centre block only) | 1 (the same board) |
| `--local_search all` | 1 (the same board) |

All three turned the same 464 into the run's 465, cell for cell: siblings fall into the same
optimum. The other boards did not move in 10 s.

### 3.5 The exact questions: 249 and 466

- **249.** For each of the nine 248s, the topper's
  `--solid --halo 1 --solid_min 249` frees the 8 empty cells and one ring of neighbours
  (32-36 cells). It proves in under 0.5 s that no break-free fill holds 249. With
  `--halo 2` (58-67 cells) the question is still open after 18 s.
- **466.** `centre_bound.py` asks, for the 465 with its body and sideburns fixed: "can the
  50-cell block be filled with at most 14 breaks?" CP-SAT gave no answer within 45 s on 4
  workers. Its fast `--parts 2` bound proves that no completion of that body beats 471: valid,
  but too weak to filter boards.

### 3.6 Which configurations deserve more compute

- **The fill's piece count is the one strong sign.** Fills of 247 pieces were 1.7% of the
  fills but gave 18% of the elites (25 of 137): about 31 elites per 1,000 dived 247-fills,
  against 2.3 per 1,000 246-fills, 13 times richer.
- **Per configuration, elites simply follow the number of fills** (rank correlation 0.62).
  Beyond that the configurations hardly differ. A chi-square test against a common
  rate per fill gives 44 on 32 degrees of freedom, and the left-column rank `l0`..`l4` makes
  no difference (2.3-3.3 elites per 1,000 fills).
- **Families are diverse.** Two elites of one configuration share 1-2 bottom rows (29 pairs
  share 6) and almost never a sideburn (8 of 385 pairs). Elites of different bottoms share no
  row. The one standout family, `j0t0r2_rndb1l4`, gave the 465, the 464 that falls into it,
  and the new 248.

## 4. What changed (dev branch `claude/modest-ramanujan-as18qu`)

### 4.1 `pipeline/slurm_beamer_array.sh`

Only the beam has a time budget now. Steps 2-3 process everything the beam gave; their
`--wall_time` is just a safety stop 10 minutes before the job ends.

| | before | after |
|---|---|---|
| Dives (`E555_diver --solid 500 --end_dive 2000 --end_polish 10000`) | 1/6 of the beam time, `--polish_top 32` | every fill, `--polish_top 8` |
| Walk (`--local_search all`, boards >= 461) | 1/24 of the beam time | every board |
| Reflow (`--no_twins --ties 1`) | 1/24 of the beam time, shared over the boards | 2 s per board |
| Reflow input | fills with >= 247 pieces | the same, plus the elites the walk kept |
| Beam of a round | 4/5 of the time left, at most `ROUND_MIN` | 2/3 of the time left, at most `ROUND_MIN` |

Estimated minutes per hour of beam, from the run's rates (0.056 s a fill, about 20k fills an
hour; the round line in the log now reports the real time of steps 2-3):

| per hour of beam | dives | walk | reflow | round |
|---|---|---|---|---|
| before (time shares) | 10 | 2.5 | 2.5 | 75 |
| after (everything) | about 19 | about 5 | about 3.5 | about 87 |

Expected effect: about 1.7 times the fills dived, plus the polish gain of section 3.2, for
rounds about 1.2 times longer. Steps 2-3 take about 0.45 of the beam time, so the 2/3 beam
share still lets the last round finish before the job ends. This is a projection: the new
script has not been run yet.

### 4.2 Topper: `--pull_to SPEC`

The topper re-places pieces with CP-SAT to minimise breaks. Among boards with equally few
breaks, it prefers those whose breaks sit closest to a target: first by rows, then by columns.
Under `--solid` the target applies to the empty cells instead. The target was always the
nearest corner; `--pull_to` makes it a choice:

| `--pull_to` | target |
|---|---|
| `corner` (default) | the nearest corner, as before |
| `top_centre` | row 15, columns 7-8: the middle of the top border (`T` in the layout of section 1) |
| `box:R0-R1,C0-C1` | rows R0 to R1, columns C0 to C1 (row 0 is the bottom, column 0 the left). `box:15,7-8` is `top_centre`; `box:13-15,6-9` is a 3 x 4 patch under it |

Example: herd the breaks of the top three block rows to the top centre. The topper's
`--holes` takes a 16x16 mask file (1 = free, first line = row 0):

```bash
python3 -c "for r in range(16): print(','.join('1' if r>12 and 2<c<13 else '0' for c in range(16)))" \
    > top3.csv
python3 src/C_tail/E555_topper.py data/seed_Edge5.txt in.csv out.csv \
    --holes top3.csv --pull_to top_centre --time_limit 120 --threads 4
```

**Status: untested on a region it can solve.** On the whole 50-cell block it stalled after
33 s with or without the option. The 30-cell region above is the next thing to try.

### 4.3 `experiments/sideburns_elite/centre_bound.py`

It lifts the centre block (or `--region EXPR`, a Python expression in `r` and `c`), keeps every
other piece where it is, and asks CP-SAT yes/no questions about how few breaks the block can
have. These are far faster to answer than "minimise".

```bash
CB=experiments/sideburns_elite/centre_bound.py
python3 $CB boards.csv bounds.csv --time 60 --boards better.csv           # improve, prove or bound
python3 $CB boards.csv bounds.csv --parts 2 --time 20                     # fast, weaker bound
python3 $CB t465.csv b466.csv --target 466 --time 600 --boards found466.csv   # the 466 question
```

| mode | question | answer |
|---|---|---|
| default | one break fewer than the board has? | FOUND: a better board (to `--boards`), asked again one lower; EXACT: the board is optimal for its body; else a proven lower bound `lb` |
| `--parts 2` | each half of the block alone, any piece, the seam not counted | a fast, valid, weaker bound |
| `--target T` | a board with T edges? | FOUND / BELOW (proof) / OPEN |

Output columns: `id, score, body_breaks, region_breaks, lb, status, ceiling`, where
`ceiling = 480 - body_breaks - lb` is a theorem: no completion of that body beats it.

## 5. Proposed next adaptations (not done)

1. **Dive the 247 fills harder.** A second diver call in the script on the fills with 247+
   pieces only: `--end_dive 10000 --end_polish 20000 --polish_top 8`. At 13 times the yield
   they are worth 5 times the time; they are 1.7% of the fills.
2. **Keep the 247+ fills.** They take about 150 KB a round gzipped, in the round folder, so the
   richest inputs can be re-dived later.
3. **A family key for the rank tool,** to keep a few elites per family when many task files
   are merged.
4. **A sharper bound.** Give `centre_bound.py` the pool-sharing split of
   `../christmas_2026/ceiling.py`: two halves sharing the 50 pieces, the 14 breaks of a 466
   split a + b. On the Christmas boards that settled tight splits in seconds.
5. **Herd, then re-dive.** Topper `--pull_to top_centre` on the top three block rows, then
   `E555_diver --reopen box:12-15,5-10` on the compact damage it leaves.
6. **Ender:** low priority. Its CP-SAT windows never gained on polished boards
   (PROJECT_E555.md 9.3).

## 6. Processing a large run, step by step

From the E555 checkout, with `RUN` set to the run's `slurm_<job>` folder.

| step | input | cost | output |
|---|---|---|---|
| 1. merge, de-duplicate, rank | every task's two files | seconds | `all.csv`, `solid.csv` |
| 2. split by score | `all.csv` | seconds | `t465.csv`, `t464.csv` |
| 3. re-dive the 464+, never worse | `t465.csv`, `t464.csv` | 120 s / 30 s a board | `t465_re.csv`, `t464_re.csv` |
| 4. reflow the 464+ for 248s | `t464.csv`, `t465.csv` | 5 s a board | `refl.csv` (248+ only) |
| 5. prove "no 249" for every 248 | `solid.csv`, `refl.csv` | under 1 s a board | `p249.csv` (empty unless a 249 is found) |
| 6. the 466 question | `t465.csv` | up to 10 min a board | `b466.csv`, `found466.csv` |

```bash
# 1-2
python3 tools/E555_rank.py $RUN/task*/best_dived.csv --unique --sort score,solid,clean \
    --out all.csv --quiet
python3 tools/E555_rank.py $RUN/task*/best_solid.csv --unique --sort solid,score,clean \
    --out solid.csv --quiet
awk -F, '$2+0 >= 465' all.csv > t465.csv
awk -F, '$2+0 == 464' all.csv > t464.csv
# 3 (then de-duplicate again with --unique: siblings converge)
bash examples/11_diver_reopen.sh BOARDS=$PWD/t465.csv OUT=$PWD/t465_re.csv \
    SECONDS_PER_BOARD=120 THREADS=4
bash examples/11_diver_reopen.sh BOARDS=$PWD/t464.csv OUT=$PWD/t464_re.csv \
    SECONDS_PER_BOARD=30 THREADS=4
# 4
cat t465.csv t464.csv > t464plus.csv
bin/E555_reflow data/seed_Edge5.txt t464plus.csv refl.csv --clue_center --no_twins --ties 1 \
    --time_limit 5 --max_empty 8 --threads 4
# 5
cat solid.csv refl.csv > all248.csv
python3 src/C_tail/E555_topper.py data/seed_Edge5.txt all248.csv p249.csv \
    --solid --halo 1 --solid_min 249 --time_limit 20 --threads 4
# 6
python3 experiments/sideburns_elite/centre_bound.py t465.csv b466.csv --target 466 \
    --time 600 --boards found466.csv
```

**Big files: one Slurm array task per slice.** Split the file once, then each task takes its
slice (step 3 shown; the other steps work the same way):

```bash
split -d -n l/10 t464.csv shard_            # shard_00 .. shard_09, whole lines
```
```bash
#!/bin/bash
#SBATCH --array=0-9 --cpus-per-task=4 --time=4:00:00
S=shard_$(printf %02d "$SLURM_ARRAY_TASK_ID")
bash examples/11_diver_reopen.sh BOARDS=$PWD/$S OUT=$PWD/$S.re.csv \
    SECONDS_PER_BOARD=30 THREADS=4
```

Where the time goes best: the 465s (steps 3 and 6), then the 464s, then the 248s with
`--halo 2 --time_limit 600` (a 249 can only hide there). The 463s come last.

## Caveats

- The dive and reflow tests used one fresh round: 1,616 fills from 3 configurations. A
  difference of 15-25% is a clear hint, not a proof. The counts at 463 are too small to rank
  the settings.
- The elite tests gave each board 10 s; the Christmas tests found gains at 120 s.
