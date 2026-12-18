# LightGBM-guided beam: a learned value for the Stage B beamer

`bin/E555_beamer_lightGBM` is the Stage B beamer (`src/B_beam/E555_beamer.c`) with
one new ability: it can rank each row's candidates with gradient-boosted decision
trees trained on what its own exhaustive search found. Every upstream flag, log
line, CSV and comment is unchanged. With the new flags off, the fork writes
byte-identical output to the upstream beamer (`check.sh` checks this).

The goal is a beam that reaches higher rows by itself, without the exhaustive
search above `--backtrack_row`, and so reaches more good boards per hour. So far
the trees pay in a different place: they choose the roots of that search
(*Results so far*). This README explains the method from the ground up. No
machine-learning background is assumed.

- [The idea: teacher and student](#the-idea-teacher-and-student)
- [A short primer on boosted trees](#a-short-primer-on-boosted-trees)
- [What the model learns](#what-the-model-learns)
- [How to run it](#how-to-run-it)
- [New options](#new-options)
- [Files and formats](#files-and-formats)
- [Guarantees and check.sh](#guarantees-and-checksh)
- [Results so far](#results-so-far)
- [Keeping the fork in step with upstream](#keeping-the-fork-in-step-with-upstream)

## The idea: teacher and student

The beamer grows boards row by row. At each row it expands every board in the
beam into all legal children (the *pool*, often 300,000 to 600,000 boards). It
then keeps the best `--beam_width` of them by a hand-made score: a one-row
lookahead, colour closure, and a Mahalanobis term on the colour mix (PROJECT_E555.md §5.4).

That score is local. It cannot see that a line is doomed three rows up. This is
why today's records use a narrow beam to row 5 or 6, then an **exhaustive
search** (`--backtrack_row`) to row 10 or 11. The search is exact but slow.

That same exhaustive search is a perfect **teacher**.

- **Training.** With `--learn_dir`, the beamer samples children from each pool,
  *before* selection, so the children it throws away are sampled too. For each
  sampled child, the beamer's own backtracker searches every completion up to the
  stop row S. It counts the boards that complete each row (`reach_r`), and
  fast-dives a few of the stop-row boards it finds. These labels describe the
  puzzle, not the beam: they would be the same whichever beam had visited the child.
- **The student.** A LightGBM model learns to predict these labels from 86
  cheap numbers about the child (its *features*). In production the beam only
  calls the model, at about 2.5 µs a child, and never runs the teacher.
- **Rounds (DAgger).** A guided beam visits states the hand beam never kept. The
  teacher labels those too, and the next model trains on every round's data. The
  labels do not depend on the beam, so pooling rounds needs no reweighting.

## A short primer on boosted trees

**A decision tree** asks yes/no questions about the features and ends in a
*leaf* holding a number. For example: "are fewer than 3 inner pieces left that fit above column 7?
Then is the slack of colour 12 at most 2? Then add −0.8."
`train/lgb_explain.py MODEL --tree 0` prints a real one.

**Boosting** builds trees one after another. Each new tree is fitted to what the
trees before it still get wrong (the gradient of the loss). The model's **raw
score** is the sum of one leaf from every tree. A few hundred small trees (31
leaves each) capture interactions that no hand formula has, such as "this colour
is short *and* the next row's first cell has one candidate". Scoring a board is
then just a few thousand comparisons.

**LightGBM** is a fast implementation. It sorts each feature into at most 255
bins and grows each tree leaf by leaf, always splitting the leaf that gains most.
Its text model format is simple, so the beamer reads it with about 300 lines of
plain C (`lgbm_model.c`) and needs no library at run time. `lgb_parity.py`
checks that the C sum equals LightGBM's to the last bit.

**Objectives.** The *loss* decides what a raw score means:

| objective | target | the raw score is |
|---|---|---|
| `poisson` | a count (boards found) | log of the expected count. These are **nats**, the unit of the hand score's own lookahead: +0.69 doubles the count. |
| `regression` (L2) | a number (rows gained, dive score) | the predicted number |
| `lambdarank` | a grade per child, compared only **within its pool** | an ordering score: only the differences between siblings mean anything |

**Early stopping and honest splits.** Training stops when a held-out set stops
improving. Children of one configuration share their whole board below the
child row, so splits are made **by configuration**: 70% train, 15% validation
(early stopping and the blend), 15% test (every number in `report.md`).
Splitting by child would leak answers and flatter every metric.

**SHAP values** split one prediction into a share per feature: "the average
score is −5.07, the colour slack pushed this one up by 1.86, the exact fits by
1.20, ...". The shares add up exactly to the raw score. `report.md` sums them by
feature group, and `lgb_explain.py --child` shows them for one board.

## What the model learns

### Labels (one record per labelled child, in `nodes.f32`)

`reach_r` is the number of boards completing row r found by the exhaustive search
above the child, for every row up to S. `found` = `reach_S`. Up to
`--learn_dives` of the stop-row boards are fast-dived (`--end_dive M`, no polish).
Children whose search exceeds `--learn_nodes` are flagged `censored` and left
out of training: a censored count is a lower bound, not a label.

The lowest affordable row is 5. A row-5 child costs about 1 M search nodes; a
row-4 child costs about 800 M. Rows 5 to S−1 are labelled.

### Targets and boosters (`train/lgb_train.py`)

| booster | target | objective | why |
|---|---|---|---|
| F | `found` = boards at the stop row | poisson | survival and fertility in one number; log E[F] in nats |
| D | rows gained above the child before the search dies | L2 | dense where F is rare: at rows 6 to 10, fewer than 1 child in 250 reaches S, but children die at very different heights |
| Q | mean fast-dive score of its sampled stop-row boards | L2 | quality of a line, for alive children only |
| R | D, as a ranking within each pool | lambdarank | the beam only ever compares siblings of one pool. F, D and Q spend capacity on what differs *between* pools (row, colours of the configuration), which the beam never needs |

### The blend: fitted to the beam's real decision

A **bundle** combines the boosters with the hand score:

    score = c·hand + a·F + b·D + q·Q + r·R

The coefficients are fitted on the validation configurations. The quantity
maximised is the one the beam acts on. In each pool that binds (more children
than width), keep the best `width` by this score; only children within the
shortlist (`--model_rerank` × width by the hand score) may move up. Then
measure the share of the **shortlist's alive** children kept, plus the share of
its depth gain (2^D − 1). Both shares come from the stratified sample, with its
inclusion weights.

The tail beyond the shortlist is the same for every score, so it is left out
of the metric. Each tail sample stands for thousands of children, and counting
them made the first version of this metric too noisy to fit to.

The search is a coordinate ascent on terms scaled to unit spread within pools.
Then each row that binds gets **its own blend**, if it has enough validation
pools and beats the shared blend there by at least 1%. The rows are different
problems: at row 5, a tenth of the pool survives to S; at row 8, one child in
several thousand does.

### The board model

A fifth booster (`board.txt`) predicts a stop-row board's fast-dive score from
the same features (with `hand` zeroed, because the teacher's boards have none).
With `--model_board`, the stop-row boards are emitted and dived best first, and
`--board_keep F` dives only the best share F. This saves dive time when the beam
reaches the stop row with many boards.

### Features (86 numbers, one C function)

`lg_features()` in `lgbm_hooks.c` computes every feature. The same function
serves the training logs, the rerank and the triage, so what the model learns
from and what it is fed cannot drift apart. The names are hashed (FNV-1a over
`v<version>` and the names). Every log and bundle carries the hash, and the
beamer refuses a bundle whose hash does not match.

| group | features |
|---|---|
| context | `row`, `orient` (clue orientation), `hand` (the hand score) |
| lookahead | `la_ok`, `la_log_nA`, `la_log1p_fB`, `la_log1p_fC`, `la_sum`: the hand score's next-row counts |
| closure and Mahalanobis | `closure_conc`, `closure_dem`, `closure`, `d2n` (raw Mahalanobis statistic) |
| frame | `corner_steps` (with `--lambda_corners`), `top_free`, `edges_free`: right-edge pieces still free |
| colour by colour | `S_c6..S_c22`: free half-edges of each inner colour, which can only pair with each other; `D_c6..D_c22`: committed demands |
| colour summaries | `S_min`, `S_max`, `S_sum`, `n_S_le0/2/4`, `S_entropy`, `D_sum`, `D_max`, `DR_max` |
| exact fits | `fit_col1..14`: unused (piece, rotation) pairs that can stand on each exposed top; `fit_min`, `fit_mean_log1p`, `fit_n_le1`, `fit_n_le3`; `fit_next_cell1`: candidates for the next row's first cell; `fit_col15`: edge pieces for column 15 |
| leftover pieces | `left_distinct`, `left_pair_adj`, `left_pair_opp`, `left_twopair_adj`, `left_twopair_opp`, `left_triple`, `left_quad`: unused inner pieces by colour pattern |

Precomputed 256-bit piece masks make the exact-fit counts a few popcounts each.
Features plus prediction cost about 2.5 µs a child on one core.

## How to run it

```bash
cd experiments/lightGBM
make ARCH=generic                       # bin/E555_beamer_lightGBM (no warnings allowed)
pip install -r train/requirements.txt   # lightgbm, numpy: only for train/
```

Every run uses the centre clue, so the chain database cache must be built with
`--clue_center`. The first run with a new `--db_file` builds it (6.4 GB of disk,
about 8 GB of RAM).

**One round, unattended** (`run_round.sh`, settings as `NAME=value`). By default
it runs what worked in the first rounds (see *Results so far*): the model chooses
the roots of today's exhaustive search.

```bash
bash run_round.sh DB_FILE=/data/E555_center.db ROUND=w0 LEARN_SEED=1000 LEARN_TIME=4h ARM_TIME=2h
less runs/w0/model/report.md            # Gate A: does the blend beat hand and GLM at the root row?
cat runs/w0/compare.txt                 # hybrid vs roots, paired on the same borders
# the pure beam instead: label rows 5..S-1 of the hand beam, compare the beams
bash run_round.sh DB_FILE=/data/E555_center.db ROUND=b0 LEARN_EXTRA= LEARN_PER_ROW=128,512 ARMS="hand model"
```

The script runs five steps: learn, train, parity, arms, compare (`STEPS=` picks
some). Every beamer command is logged with `--print_cmd`. For DAgger rounds, pass
`MODEL=` (the beam model of the learn run) and `LEARN_DIRS=` (every round's labels).

**By hand**, step by step:

```bash
# 1. label: the hand beam, the teacher on every row 5..S-1
bin/E555_beamer_lightGBM ../../data/seed_Edge5.txt --random_edges --samples 0 --top_columns 2 --clue_center \
  --beam_width 10000 --stop_row 11 --end_dive 200 --emit_score 450 --threads 32 --rng_seed 1000 \
  --db_file /data/E555_center.db --out_dir runs/r0/out --learn_dir runs/r0/learn --wall_time 8h --print_cmd
python3 train/lgb_data.py runs/r0/learn                     # labels by row, dives, censoring
# 2. train: boosters, blend, board model, report
python3 train/lgb_train.py runs/r0/learn --out runs/r0/model
python3 train/lgb_explain.py runs/r0/model/node_R.txt --importance --tree 0
python3 train/lgb_explain.py runs/r0/model/node_F.txt --child runs/r0/learn --row 5 --pick alive
python3 train/lgb_parity.py runs/r0/model/bundle.txt runs/r0/learn
# 3. use it: same command, a fresh seed, without --learn_dir, with the model
bin/E555_beamer_lightGBM ... --rng_seed 5000 --model runs/r0/model/bundle.txt \
  [--model_board runs/r0/model/board_bundle.txt --board_keep 0.5]
```

**Comparing arms.** Arms that share `--rng_seed`, `--random_edges` and
`--threads` see the same borders in the same order. `train/lgb_compare.py`
pairs them configuration by configuration and reports:

- per arm: survivors, extinction rows, stop-row boards per hour, and boards at or
  above each threshold per hour;
- per pair: sign tests on reaching the stop row, boards found and best dive.

Judge at **equal wall-clock** and on survivors, never on beam width.

## New options

Every upstream option is unchanged (PROJECT_E555.md §5.16). The new ones:

| flag | default | meaning |
|---|---|---|
| `--learn_dir DIR` | off | Teacher labelling. Logs go to DIR; a second run appends and continues the configuration numbering. Needs `--end_dive M`. Refuses `--incomplete_top`, `--sideburns`, `--center_block`, `--backtrack_unlock_right` and `--emit_hinges`. |
| `--learn_rows A-B` | 5..S−1 | Child rows labelled; with `--backtrack_row N`, at most N (the search above has no pool). |
| `--learn_per_row L1[,L2..]` | 128,512 | Children labelled per configuration at the first learn row, the next, ...; the last count holds above. Row 5 costs about 1 M nodes a child, rows 6 and up about 5 k. The sample is stratified around the `--model_rerank` shortlist (see *Files and formats*). |
| `--learn_nodes N` | 1e8 | Search nodes per child; beyond it the child is censored. |
| `--learn_dives m` | 4 | Stop-row boards dived per labelled child, 0..16. They are chosen by a bottom-m sketch of their hashes, so the choice is the same at any thread count. |
| `--learn_boards B` | 2048 | The beam's own dived stop-row boards logged per configuration. |
| `--model BUNDLE` | off | Rerank each pool by `hand_coef·hand + W·Σ coef·raw`, per row as the bundle says. |
| `--lambda_model W` | 1 | The weight of the model part. 0 switches the rerank off; the output is then byte-identical to a run without `--model`. |
| `--model_rows A-B` | the bundle's | Rows reranked. |
| `--model_rerank R` | 4 | Rerank the best R × width children (0 = the whole pool). The rest follow in hand order. |
| `--model_temp T` | 0 | Gumbel noise of scale T on the blended score, keyed by the child's signature, so seeded runs repeat. |
| `--model_board BUNDLE` | off | Emit and dive the stop-row boards best first by a board model. |
| `--board_keep F` | 1 | Keep only the best share F of them. |
| `--model_selftest FILE` | — | Print a bundle's raw scores for a float32 feature file, then exit (used by `lgb_parity.py`). |

New output appears only with a new flag:

- `--print_cmd` lists the new flags with their values;
- `[lgbm]` lines at start (the features, the learn settings, the model, its terms and per-row blends);
- per labelled row under `--verbose`;
- `[sum] lgbm learn:` and `[sum] lgbm model:` (µs per child, time split).

## Files and formats

| file | written by | contents |
|---|---|---|
| `nodes.f32` | `--learn_dir` | One float32 record per labelled child: `cfg row pos kept width stratum weight hand censored nodes found reach_0..15 n_dived dive_0..m-1`, then the 86 features (`f:<name>`). `pos` is the child's rank in the hand-sorted pool. `weight` is its inclusion weight. Format 2 (`meta.json`) samples 3/8 from the kept top `width`, 3/8 from the rest of the `--model_rerank` shortlist and 1/4 from the tail; format 1 sampled half from the top and half from everything else. `stratum` says which. |
| `boards.f32` | `--learn_dir` | One record per dived stop-row board: `cfg row source prow pos hand score` + features. `source` 0 = the beam's own (prow −1), 1 = found by the teacher above the child at row `prow`, keep position `pos`. |
| `rows.csv` | `--learn_dir` | Per configuration and labelled row: candidates, kept, width, binding, labelled, nodes, censored, alive, boards, seconds. |
| `configs.tsv` | `--learn_dir` | Configuration index, id (`rndb3l1`), hash. |
| `meta.json` | `--learn_dir` | Column names, feature names, version and hash, stop row, dive settings, the full command. |
| `bundle.txt` | `lgb_train.py` | `feature_version`, `feature_hash`, `feature_count`, `rows lo hi`, `hand_coef c`, `term coef file`..., then optional `row R hand c1 c2 ..` lines (per-row coefficients, one per term in order). |
| `node_{F,D,Q,R}.txt`, `board.txt` | `lgb_train.py` | LightGBM text models. Numerical splits only, no missing-value handling (`use_missing=false`), single class. The C reader refuses anything else. |
| `report.md`, `metrics.json` | `lgb_train.py` | Labels by row, the decision table (test configurations), bootstrap CIs, the blend, the board model, and SHAP by feature group. |

A learn run's `[sum] end dives` line counts the teacher's dives as well as the
beam's. `[sum] lgbm learn` says how many of them were the teacher's. Teacher
dives use their own streams, so the beam's boards dive exactly as without
`--learn_dir`.

## Guarantees and check.sh

```bash
bash check.sh DB_FILE=/data/E555_center.db THREADS=4      # ~10 min on 4 cores, DB cached
```

The script checks, in order, and stops at the first failure:

1. Build: the fork and the upstream reference compile without a warning.
2. **Identity**: with no new flag, the fork's CSV is byte-identical to upstream's (`git show 280f5b3:src/B_beam/E555_beamer.c`, built against the current shared sources).
3. **Learn-neutral**: `--learn_dir` leaves the CSV identical, and the logs read back.
4. A smoke training run.
5. **Parity**: C and Python raw scores agree within 1e-5. They usually agree exactly.
6. **W = 0**: `--model ... --lambda_model 0` gives an identical CSV.
7. A guided run with `--model` and `--model_board` finishes, with every upstream summary line.
8. A bundle with a wrong feature hash is refused.

The teacher's searches run one per thread with no work splitting, so their counts
are exact and independent of the thread count. The rerank breaks ties as the
upstream sort does. A seeded guided run therefore repeats on the same build and
thread count, like the upstream beam.

## Results so far

*One 4-core container: two label rounds (90 and 45 minutes) and eight arms of
30 minutes, all at base 2b8f2ec, before the dead-start test: every "hand" and
"hybrid" arm below is the beamer without it.* The runs that settle the size of
the gain belong on a workstation (`experiments/command_scratch.txt`, 2026-12-17).

**In one paragraph.**

- *Exhaustive-search labels do not make a better beam.* The round-0 model kept
  more surviving children offline, but every beam arm that used it did worse or
  no better online.
- *They do make a better choice of roots.* There, the label is exactly what the
  search will find. Trained on 45 minutes of root labels, the model chose the
  20,000 row-6 roots of today's route. It found more stop-row boards than the
  hand score on 219 of 258 paired configurations (fewer on 37). Per hour it
  wrote 31% more boards at 456 or above, and its best board was higher about
  twice as often as lower (71 to 37).

### Round 0: the labels

The hand beam ran at K = 10,000 to S = 11 on random borders: `--rng_seed 1000`, 90 minutes on 4 threads.

- 721 configurations; 42% reached row 11.
- 1.85 M children labelled, using 100 G exact search nodes. The teacher took 8 of
  the 89 minutes: labels are cheap, so a workstation can label 4× more per row.
- 34,351 stop-row boards dived.

| row | labelled | reach row 11 | mean rows gained |
|---|---|---|---|
| 5 | 91,003 | 10.9% | 3.19 |
| 6 | 364,032 | 0.34% | 0.49 |
| 7 | 364,032 | 0.07% | 0.22 |
| 8 | 364,032 | 0.02% | 0.17 |
| 9 | 364,032 | 0.01% | 0.03 |
| 10 | 298,118 | 0.15% | 0.00 |

The **pools** of rows 5 to 7 hold 250,000 to 600,000 children, and the beam keeps
10,000. Most children above row 5 die within a row.

### Gate A: does the model keep more survivors?

These are held-out test configurations (108 pools per row). Each cell is the
share of the pool's surviving children that the kept 10,000 contain
(inclusion-weighted, shortlist 4 × width). This is the *first* metric: the whole
pool, tail included (see *The arms* for why it was replaced).

| row | hand | GLM on hand parts | F | D | R (rank) | bundle |
|---|---|---|---|---|---|---|
| 5 | 0.117 | 0.160 | 0.160 | 0.180 | 0.182 | **0.175** (+0.058, CI +0.033..+0.082) |
| 6 | 0.080 | 0.101 | 0.103 | 0.143 | 0.156 | **0.158** (+0.078, CI −0.004..+0.169) |
| 7 | 0.284 | 0.356 | 0.472 | 0.657 | 0.529 | **0.529** |
| boards found, kept share | 0.197 | 0.221 | 0.241 | 0.245 | 0.254 | **0.247** |

At row 5 the model keeps half as many survivors again as the hand score; at row 6
about twice as many.

The same bundle under the *shortlist* metric (the share of the shortlist's
survivors kept, the only children a rerank can move):

| row | hand | F | D | R | shared blend | blend − hand (95% CI) |
|---|---|---|---|---|---|---|
| 5 | 0.306 | 0.419 | 0.472 | 0.477 | 0.457 | +0.151 (+0.088..+0.209) |
| 6 | 0.326 | 0.416 | 0.579 | 0.631 | 0.489 | +0.163 (−0.062..+0.429) |
| 7 | 0.343 | 0.571 | 0.794 | 0.639 | 0.639 | +0.296 (+0.000..+0.546) |

Row 6 rests on only 35 surviving samples in the shortlist beyond the kept 10,000:
the first sampler put 17 children a pool there. The quality booster Q found almost nothing: the fast-dive
score of a line's stop-row boards is not predictable from its row-5..10 state.
Its blend weight is 0.

### What the trees found

The strongest feature in every booster is `fit_next_cell1`: how many unused
pieces fit the next row's first cell. That cell's left colour is fixed by the
left border column and its bottom by column 1's top. The hand lookahead
(`child_lookahead`) counts database chains for the next row **without checking
which pieces are used**. So a child whose next row cannot even start keeps a
normal score.

Measured on the labelled children inside the kept beam, these dead-start
children hold:

| row | 5 | 6 | 7 | 8 | 9 | 10 |
|---|---|---|---|---|---|---|
| share of the kept beam with no free piece for the next first cell | 7.1% | 10.7% | 14.7% | 22.7% | 30.4% | 38.2% |

The teacher confirms that not one of them reaches the next row. The model
learns to push them out. The next features are the mean exact fit over the 14
exposed tops (`fit_mean_log1p`), the hand score and its lookahead, and the clue
orientation.

The upstream beamer and finalizer now drop these children with that exact test,
at the cost of a few bit tests (PROJECT_E555.md 5.5, "Dead start"), and this
fork has it too (base 280f5b3). So `fit_next_cell1` is never 0 on a child in
the pool any more, and the models below, trained on pools that still held these
children, are out of date: train a new round on fresh labels. Old labels stay
true (they describe the puzzle), but their pools and sample weights describe
the beam before the test.

### The arms

Six arms ran for 30 minutes each on the same fresh borders (`--rng_seed 5000`,
which the model never saw), K = 10,000, S = 11, 4 threads, `--end_dive 200`.
Summary from `train/lgb_compare.py`:

| arm | what changes | configs | reached row 11 | boards found / h | boards ≥ 454 / h | best |
|---|---|---|---|---|---|---|
| hand | upstream beam | 301 | 39% | 1,036 | 12 | 456 |
| model | `--model`, rows 5..10 | 244 | 32% | 527 | 6 | 455 |
| model5 | `--model --model_rows 5-5` | 263 | 38% | 862 | 6 | 456 |
| deadstart | a one-split tree: hand score − 1000 for dead starts | 284 | 44% | 1,030 | 8 | 456 |
| hybrid | `--backtrack_row 6`: today's route | 269 | 99% | 129,638 | 3,378 | **459** |
| model_hybrid | the hybrid, with the model choosing row 5 and the row-6 roots | 223 | 100% | 99,239 | 2,624 | **459** |

Paired, configuration by configuration:

| comparison | stop-row boards found: better / worse | best dive: better / worse |
|---|---|---|
| model vs hand | 52 / 77 (p = 0.03) | 52 / 76 (p = 0.04) |
| model5 vs hand | 48 / 61 (p = 0.25) | 45 / 51 |
| deadstart vs hand | 30 / 19 (p = 0.15) | 24 / 12 (p = 0.07) |
| model_hybrid vs hybrid | 100 / 120 (p = 0.2) | 70 / 65 |

**Reading it.**

- **No learned arm beats its baseline online**, although the offline table above
  is significant at row 5. Two reasons stand out:
  - *Policy mismatch.* The teacher labels say whether a completion *exists*. The
    beam above the row still chooses by the hand score. The children the model
    adds are ones the hand score dislikes, and so are their descendants, which
    the next row's hand selection drops. `model5` shows it: 15 points more
    survivors kept at row 5, and no more boards at row 11.
  - *A noisy first metric.* The model at rows 6 to 10 was fitted to recall
    estimates in which one tail sample (weight ~2,000) could swing a pool. It
    learned to ignore the hand score there (`hand 0` in its row blends), and the
    full `model` arm is clearly worse.

  Both are now addressed: the sampler covers the shortlist, the metric scores
  only the shortlist, and labelling comes before the rerank, so later rounds log
  the hand rank.
- **The dead-start rule** is the one positive trend: more configurations reach
  row 11 and more best scores are higher. Per hour it is level, because it pays
  for all 86 features to use one. Built into the upstream beamer as an exact
  test, it costs nothing (PROJECT_E555.md 5.5):
  - the beam alone reached row 11 on 53% of configurations instead of 39%;
  - today's route found 28% more stop-row boards an hour, and 58% more at 456
    or above.
- **Cost.** The round-0 bundle has 1,435 trees: about 7 µs a child, 13% to 21% of
  a run. A model must beat the hand score by more than that.
- **Today's route is the bar.** At S = 11 the exhaustive search from row 6 is
  cheap (7 s a configuration). It reaches row 11 in 99% of configurations, and
  finds 125 times the boards per hour of the beam alone. A learned beam should
  aim where that search is no longer cheap: S = 12 or 13, or a search from row 7
  or 8. Choosing the roots of such a search is where the teacher's label is
  exactly right: a root is productive if and only if it is alive.

### Round r1: the model chooses the roots

Round r1 labels only the rows that today's route actually decides by score:

- row 5, the last beam row;
- row 6, where `--backtrack_row 6` keeps 2 × K = 20,000 roots for the exhaustive
  search to row 11.

Above row 6 nothing is chosen by score: the search visits everything. A root's
label, the number of stop-row boards the search finds from it, is therefore
exactly what keeping it is worth.

**The learn run.**

- Settings: today's route, `--rng_seed 2000`, 45 minutes, `--learn_per_row 128,2048`.
- 365 configurations and 794,000 children labelled, with the format-2 sampler.
- The teacher took 4 of the 45 minutes; training took 2.6 minutes.
- At learning rate 0.1 the bundle has 444 trees (F 136, D 210, R 97, Q 1). It
  costs 3.3 µs a child.

**Gate A** (shortlist metric, 59 test pools per row):

| row | hand | GLM | F | D | R | blend | blend − hand (95% CI) | blend − GLM (95% CI) |
|---|---|---|---|---|---|---|---|---|
| 5 | 0.351 | 0.434 | 0.430 | 0.464 | 0.475 | **0.477** | +0.126 (+0.085..+0.166) | +0.043 (+0.011..+0.076) |
| 6 | 0.326 | 0.511 | 0.635 | 0.485 | 0.594 | **0.635** | +0.309 (+0.238..+0.372) | +0.125 (+0.058..+0.195) |

At row 6 the hand score keeps a third of the shortlist's live roots and the
blend keeps two thirds. Row 6 earned its own blend: in spread units, hand 0.25,
F 4, D 2, R 2. The shared blend (hand 1, F 0.5, D 1, R 4) serves row 5.

**The arms.** These ran on the same 30 minutes and borders as before
(`--rng_seed 5000`), each against the hybrid arm, today's route:

| arm | the model reranks | configs | boards found / h | ≥ 454 / h | ≥ 456 / h | ≥ 457 / h | best |
|---|---|---|---|---|---|---|---|
| hybrid | nothing | 269 | 129,638 | 3,378 | 289 | 78 | 459 (once) |
| rows56 | the row-5 beam and the row-6 roots | 79 (stopped) | 93,764 | 2,323 | 273 | 77 | 459 |
| **roots** | the row-6 roots only (`--model_rows 6-6`) | 258 | **152,037** | **3,903** | **379** | **116** | **459 (twice)** |

| paired with hybrid | stop-row boards found: better / worse | best dive: better / worse / tied |
|---|---|---|
| rows56 (79 configurations) | 21 / 58 (p = 4e-5) | 26 / 25 / 28 |
| **roots** (258 configurations) | **219 / 37 (p = 1e-32)** | **71 / 37 / 150 (p = 0.001)** |

The rows56 arm was stopped once it was clearly worse.

**Reading it.**

- **Roots work.** Per hour, the roots arm finds 17% more stop-row boards,
  16% more boards at 454 or above, 31% more at 456 and 49% more at 457. Two
  things explain why it runs 4% fewer configurations in the same time:
  - the model costs 68 s of the 30 minutes: 80,000 children a configuration
    (4 × 20,000) at 3.3 µs each;
  - the search spends longer on productive roots: 40.9 G nodes against 29.3 G.

  The best dive is higher on 71 configurations and lower on 37.
- **Row 5 does not work, even with this model.** A row-5 child's label counts
  every completion of every one of its row-6 children. The route, however,
  keeps only the 20,000 row-6 roots it ranks best, so the label overstates what
  the route will get from a row-5 child. Reranking row 5 also changes which
  row-6 pools the root model sees, away from the hand-selected ones it was
  trained on. These two causes are not yet separated. Either way, the rule from
  round 0 holds: a teacher label helps only where it equals what the policy
  will get, and at the root row of an exhaustive search it does.
- **The next step is a workstation.** Run the same at higher stop rows
  (`STOP_ROW=12`), and with the search starting from row 7 or 8, where it is no
  longer cheap and the choice of roots matters more. Then judge the arms on the
  full tail (`E555_diver --end_dive 10000 --end_polish 20000` on each arm's best
  50). Commands are in `experiments/command_scratch.txt`.

## Keeping the fork in step with upstream

The fork is `src/B_beam/E555_beamer.c` at commit **280f5b3** (the Makefile's
`BASE`; the dead-start test was ported from 2b8f2ec this way), changed only in
these places, each marked `/* LGBM */`:

- `#include "lgbm_hooks.h"` and `#include "lgbm_hooks.c"`;
- two lines in the backtracker: the teacher's node cap in `bt_cell`, and the
  teacher's stop-row capture in `bt_close_row`;
- `lg_emitted()` in `emit_stop_row`;
- `lg_config_begin`, `lg_row` and `lg_stop_row` in `beam_search_config`;
- `lg_config_end` after each `dive_config()`;
- `lg_dive_params`, `lg_init`, `lg_finish` and the `--model_selftest` exit in `main`;
- the new flags in the parser, the usage text and `print_cmd()`.

To follow upstream:

1. Take `git diff 280f5b3 -- src/B_beam/E555_beamer.c`.
2. Apply it to `E555_beamer_lightGBM.c`.
3. Set `BASE` to the new commit.
4. Run `check.sh`.

Changes to the shared sources (`E555_database.c`, `E555_dive.c`) need only a
rebuild and `check.sh`. If a feature's meaning changes, bump
`LG_FEATURE_VERSION` in `lgbm_hooks.c`; old logs and bundles are then refused
instead of misread.
