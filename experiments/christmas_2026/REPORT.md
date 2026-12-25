# A Christmas night with 29,280 Eternity II partials

*A play report. Christmas 2026.*

Thank you for the present! Two files, `beam_cb8s10b6w8k_Dec18.csv` (14,097 boards) and
`beam_cb8s10b6w5k_Dec21.csv` (15,183 boards). Every board is a beamer partial with rows 0..10
complete, an 8-wide centre block (columns 4..11) rising to the top border, and the centre
clue in place: 216 pieces, not one break. That leaves two 5 x 4 holes at the top corners and a
pool of 40 pieces (2 corners, 14 edges, 24 inner) to finish the job. Here is what one night
of play found.

## The scoreboard

| goal | your record | tonight | how many |
|---|---|---|---|
| correct edges | 465 / 480 | **465**, a tie | 20 distinct boards from 6 different partials (`best_465.csv`) |
| solid pieces, no breaks | 248 / 256 | **248**, a tie | 46 distinct boards from 46 different partials, each one a proven optimum of its holes (`solid_248.csv`) |
| meet in the middle (your idea) | new game | **455** | rows 0..3 of one partial under rows 0..3 of another, turned upside down (`frankenstein_455.csv`) |

No 466 and no 249 tonight. For 249 that is now a theorem about every partial of the corpus
(section 5); for 466 nearly so: 1,805 of the 1,809 strongest partials provably cannot be
completed to it (section 4). The night ended with something I did not expect at the start:
**a proof, for each top partial, of how high it could ever go**, whatever solver finishes it.
It turns the question "why do we keep landing on 465?" into numbers. See section 4.

Every board keeps the centre clue on a valid cell (piece 139, 1-based, at one of its four
orientations).

## 1. A first look: the screen

Every board was dived with `E555_diver --end_dive 2000 --end_polish 2000` (505 s for all 29,280
on 4 threads):

| edges | 465 | 464 | 463 | 462 | 461 | 460 | 459 | 458 | 457 | 456 | 455 | 454 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| boards | 1 | 23 | 232 | 1,553 | 5,220 | 9,112 | 7,795 | 3,958 | 1,153 | 205 | 23 | 5 |

The top 1,000 then got a deep dive (40,000/40,000): 465:3, 464:40, 463:316. Local search
(`--local_search all --end_polish 20000..50000`, two rounds) lifted the elite from 10 to
20 distinct 465s. The ender (overnight profile) left eleven of them exactly where they were.
465 is a sticky number for this corpus, and section 4 explains why.

Some fun facts about the corpus itself:

- **It is wonderfully diverse.** 29,280 boards have 10,721 different bottom rows and 13,205
  different rows 0..1. Rows 0..10 differ in 17,946 ways. Most beamer roots gave one or two
  complete centre blocks: those blocks are rare jewels (the doc measures 2 per 73.5 M
  stop-row boards in one setting).
- **Width 5,000 is as good as 8,000.** Boards with screen >= 463: 8.9 per 1,000 at width 5k,
  8.6 per 1,000 at width 8k. The wider beam bought nothing in quality.
- **The column rank works.** In the beamer id `rndb<b>l<c>`, `l` is the rank of the left
  column (best first). Mean screen by rank: l0 459.61, l1 459.25, l2 459.26, l3 458.64,
  l4 458.04, l5 457.68.
- **The early rows decide a lot.** Among boards that share rows 0..1, the screen varies
  three times less than over the whole corpus (variance 0.51 against 1.63). Sharing rows
  0..10 only brings it to 0.45. The configuration is about 70% of the story.
- **What a board leaves over hardly predicts its score.** A ridge model on the 40 pool pieces
  explains 8% of the variance (held out), and colour counts explain 2%. Corner 2 stays in the
  pool in 80% of the boards, corner 1 in 11%, and the centre clue never.

## 2. The frame: can the pool close it at all?

The 14 edges and 2 corners left must thread both top corners: a chain of 8 frame cells from
the top of (10,0) round to the left side of (15,4), and another on the right. That can be
counted exactly (`frame_closures.py`):

- both corners closable: 22,880 boards (78%), mean screen 459.93, **all 24 boards at >= 464**;
- one corner only: 5,094 (mean 458.61, best 463); neither: 1,306 (mean 458.29, best 462).
- A typical board has 288 perfect frame closures (quartiles 160-528).

Dives seeded with 18,032 perfect frames of the top 20 boards found the same 465s as plain
dives. The dives already find good frames: the frame is necessary, not sufficient.

## 3. Where the breaks live

On the twenty 465 boards, the 15 breaks are spread like this (number of break ends per cell
over the 20 boards; rows 8..15):

```
15  0  1  4  6  0  0  0  0  0  0  0  0  0  2  2  0
14  7 14 17 18  3  0  0  0  0  0  0  3  4 18 15  5
13  9 30 23 18  2  1  0  0  0  0  0  0 16 28 24  5
12  9 36 16 18  2  0  0  0  0  0  0  9 23 20 26  1
11  6 23 10 22  8  0  0  0  0  0  0  9 15  7 15  8
10  0  3  4  9  0  0  0  0  0  0  0  0  5  5  1  0
 9  0  2  1  0  0  0  0  0  0  0  2  2  2  0  0  0
 8  0  0  0  0  0  0  0  0  0  0  2  2  2  0  0  0
```

11.5 breaks per board inside the holes, 3.05 on their rim and 0.45 in the body. The hottest
cells are the inner cells next to the left frame, (12,1) and (13,1). The bodies are rigid
too: in the partial behind the first 465, **none** of the 1,210 small windows (1x2 up to 4x4)
can be re-tiled without breaks, even with the 40 pool pieces on offer (the partials behind
three 464s have one or two such swaps each). Everything happens in the two holes.

## 4. The new toy: a proven ceiling for every partial

Here is the idea. Take one hole alone and ask CP-SAT a yes/no question: *can this hole be
filled with at most k breaks?* Let the hole take **any** piece off the board, even ones
the other hole needs. Then climb k = 4, 5, 6, ... until the answer stops being a proof of
"no". The body has no breaks, and the two holes never touch, so

```
ceiling = 480 - (fewest breaks TL could have) - (fewest breaks TR could have)
```

is a theorem about the partial: no completion of it can beat that number, whatever finds
it. Only moving the body can (local search does, see below). The surprise of the night:
asked as a yes/no question, CP-SAT answers in a fraction of a second (one TL: "<= 5?"
INFEASIBLE in 0.9 s), while asked to *minimise*, it had not proved the same hole's optimum
after 60 s. About 5-10 s per partial on one core (`ceiling.py`).

The 419 top partials scanned (every partial with best known >= 463, and 54 with 462),
by best known score and proven ceiling:

| best known \ ceiling | 464 | 465 | 466 | 467 | 468 | 469 | 470 | partials |
|---|---|---|---|---|---|---|---|---|
| 465 |  |  |  |  | 2 | 2 |  | 4 |
| 464 |  |  | 12 | 19 | 8 | 1 | 1 | 41 |
| 463 | 4 | 26 | 124 | 121 | 37 | 8 |  | 320 |
| 462 | 1 | 16 | 19 | 15 | 3 |  |  | 54 |

And a random sample of 101 partials from the whole corpus (mean best known 459.5):

| ceiling | 463 | 464 | 465 | 466 | 467 | 468 |
|---|---|---|---|---|---|---|
| partials | 5 | 39 | 34 | 18 | 4 | 1 |


What it says:

- **The elite are close to their limits.** For 84% of the top partials the proven ceiling is
  only 2-4 edges above their best completion so far. 30 partials with a best of 463 have a
  ceiling of 464 or 465: they can never beat the record, however hard we dive.
- **The four partials that gave 465 by plain dives have ceilings 468 and 469.** The family
  `cb8s10b6w8k_d_rndb1853l0` (Dec18 line 7961) has the highest ceiling seen: **470**, with
  TL needing at least 6 breaks and TR at least 4.
- **Joint questions give proofs, or records.** With `--target 466` the two holes are asked
  together, sharing the pieces, once per split of the 14 breaks a 466 allows
  (TL <= a, TR <= b). A split near a hole's minimum is so tight that CP-SAT answers in
  7-30 s, and on a ceiling-466 partial that single split decides everything. The middle
  splits need company: three CP-SAT workers prove in one or two minutes what one worker
  leaves open after 100 s.
  The night's verdicts: **130 partials asked "466?" jointly, 130 times "no"**, and not one
  split left open (the afternoon added 1,217 more, see below):
  - **all 45 partials whose best completion is 464 or 465**;
  - **the four partials that gave 465 by plain dives are now solved exactly**: their 465
    is the best any completion can do. Dec21 lines 7809 (`f_rndb1787l0`), 10453
    (`h_rndb105l4`), 10605 (`h_rndb491l0`) and 12066 (`i_rndb219l1`), each settled in 2-5
    minutes on 3 workers. A partial of Eternity II with a known optimum is a rare pet;
    now there are four.
  - 62 partials with a best of 463 and ceiling 466 (one split each, 4-30 s on one worker);
  - all 23 random-sample partials whose ceiling allowed a 466.

**The highest ceiling of the corpus, cleared.** The 470 partial (`d_rndb1853l0`, Dec18
line 7961) needed five joint splits, TL <= 6..10 with TR <= 8..4: all INFEASIBLE, in 4.6
minutes on 3 workers. Its relaxed 470 drops to at most 465 once the two holes must share.

**Why sharing costs so much: the holes split the pool exactly.** The pool is exactly the
holes' size: 2 corners, 14 edges and 24 inner pieces for 2 corner, 14 edge and 24 inner
cells. So the holes do not merely compete. Whatever 20 pieces TR takes, TL gets the other 20.
On the 470 partial, TR has exactly six fills with 4 breaks (as piece sets; with 5 breaks,
more than 160) and TL five with 6 breaks. Every one of TR's six uses corner 2 and edges 4, 26 and 36 (CSV piece ids, from
0). Five inner pieces, **75, 80, 140, 167 and 185**, are in every best fill of *both* holes.
Only one hole can have them. Give TR any of its six best fills, and TL's exact minimum with
the 20 pieces left over is **12 or 13** breaks, not 6: 16 or 17 in all, 463-464 at best.
The other way round is worse: give TL any of its five best fills and TR needs 13 or 14
breaks with what is left. The good completions live in the middle, with neither hole at its
best, and that is exactly where the proofs are hardest: freedom grows very fast with each
break.

**Moving the body: the loophole, closed too.** A ceiling is about completions; local search
may also move body pieces, and on the 470 partial it did. It carried body piece 63 from (8,11)
into the TR hole and set pool piece 91 in its place, and the same with 146 and 148 at (9,11):
two breaks paid in the body for three fewer in the holes, and a 465 although this partial's
best completion is 464. (Is 465 reachable with the body fixed? Two of its six splits ran out
of time at 15 minutes each, so that one stays open.) Then each local-search board's body was
treated as a partial of its own and asked whether its holes could do one break better: the
three bodies with one break and the one with two said no, every split refuted.

**Freeing the halo: more room, much harder proofs.** `ceiling.py --grow 1` also frees row
10 under each hole and the centre block's outer column beside it: two regions of 30 cells
and 60 pieces. On the 45 partials whose best completion is 464 or 465 the ceilings rise by
about 2.5: 468 (3 partials), 469 (16), 470 (21), 471 (2), 472 (3); the 470 partial goes to
472 (TL >= 5, TR >= 3). But the joint questions get much harder. On the 470 partial the
split TL <= 5 / TR <= 9 was refuted in 108 s, then TL <= 6 / TR <= 8 was still open after
15 minutes, and so was even the tightest split of a grown-468 partial after 10 minutes on 4
workers. Trying to *find* instead of prove: CP-SAT maximising both halo regions, started
from a 465 board (two bodies, 8 minutes each), did not gain a single edge. So the halo is
where a 466 could still hide, and it is out of reach of these proofs in minutes. A good job
for a long night on a big machine (section 8).

**What it means for the whole corpus.** In the afternoon the scan went on until **every
partial with a screen or best known of 462 or more, 1,809 in all, had a proven ceiling**,
and then every one of them that could still allow a 466 was asked the joint question
(one worker, 60-90 s a split; the few that timed out were asked again with 3-4 minutes):

| the 1,809 strongest partials | partials |
|---|---|
| ceiling 465 or less | 481 |
| ceiling 466, joint 466 refuted | 765 |
| ceiling 467, joint 466 refuted | 454 |
| ceiling 468-470, joint 466 refuted | 105 |
| still open (a split ran out of time) | **4** |
| a 466 found | 0 |

So **1,805 of the 1,809 strongest partials (99.8%) provably cannot be completed to 466.**
With the body fixed, a completion record can only hide in four partials, all with ceiling
469: Dec21 lines 5407 (`cb8s10b6w5k_d_rndb2278l0`), 9325 (`cb8s10b6w5k_g_rndb1465l5`) and
10611 (`cb8s10b6w5k_h_rndb494l2`), and Dec18 line 5087 (`cb8s10b6w8k_c_rndb712l3`). They are
the last four doors, and an hour of CP-SAT per split on a bigger machine would open or shut
each. In the random sample of the whole corpus, 78 of 101 partials have a ceiling of 465 or
less and the other 23 failed the joint test, so (rule of three) at most about 3% of the
weaker partials could still hold a 466. For your own runs: **about three partials in four
can be skipped outright in a record hunt** (their ceiling is 465 or less), and for the
strongest ones `partials_ranked.csv` gives the verdict directly.

Two smaller facts: the holes are equally hard (mean lower bound 6.9 breaks for TL and 6.9
for TR over the 520 partials with a ceiling, each the larger one about a third of the time),
and on the random sample the ceiling ranks the partials much like 2000 dives do (Spearman
0.46 against the best known score), for a few seconds of CP-SAT.

So the reason we keep landing on 465 is not that the dives are weak. The partials themselves
leave room for at most two or three more edges, and the two holes must share one pool of
40 pieces to use them.

## 5. Solid pieces: the exact maximum of every hole

`solid_cpsat.py` places as many pool pieces as possible in the holes with **no break at
all**, empty cells allowed, exactly (CP-SAT, about 0.6-1.3 s per board). The census:

**Every one of the 29,280 partials** was asked "can the holes hold 248 pieces with no
break?" (`--min 248`, one CP-SAT worker each, four processes, just under four hours of wall
clock, shared with the ceiling runs). **46 partials reach 248, 46 different bodies from 15 of
the 18 runs, and for each of them 248 is proved optimal. No partial reaches 249.** Every
other partial was proved to stay below 248 (eight boards timed out while their process was
paused; rerun alone, each was refuted in about 2 s).

The 248s are not spread evenly. They gather where the dives were good too (all partials,
by screen score; 45 of the 46 also have both top corners closable):

| screen (edges) | 465 | 464 | 463 | 462 | 461 | 460 | 459 and below |
|---|---|---|---|---|---|---|---|
| partials | 1 | 23 | 232 | 1,553 | 5,216 | 9,099 | 13,156 |
| reach 248 | 0 | 4 (17%) | 9 (3.9%) | 19 (1.2%) | 12 (0.2%) | 2 | **0** |

So the two records pull apart on the finished boards (below) but agree on which partials
are worth playing.

- A 248 board leaves 8 cells empty: 4 per hole in 30 of the 46, 5 and 3 in the rest. The
  frame is complete in 33 of them; the other 13 leave one frame cell empty. The empty cells
  make a checkerboard-like lace (percent of the 46 boards with each cell empty; `#` is the
  centre block):

```
15   .   2   .   2   #   #   #   #   #   #   #   #   4   2   4   .
14   .  54  17  59   #   #   #   #   #   #   #   #  41  39  35   2
13   .  11  20  20   #   #   #   #   #   #   #   #  28  15  20   4
12   .  28  17  41   #   #   #   #   #   #   #   #  26  26  22   .
11   2  48  26  48   #   #   #   #   #   #   #   #  57  17  57   4
```

  A piece surrounded by empty cells has nothing to break, so the best fills alternate full
  and empty cells next to the fixed colours of row 10 and the centre block.
- Letting the 60-cell halo move as well (row 10 and columns 4/11 above it) does not help:
  on a 248 board, CP-SAT **proved** that 249 is impossible there (170 s).
- **The two records pull apart.** The exact 247 fill of the best edge partial, closed by the
  backtracker, gives only 458-460 edges, against 465 by dives. Holes left empty and holes
  filled with a few breaks want different pieces in different places.

## 6. Meet in the middle (your idea)

Two boards whose bottoms share no piece can be stacked: A's rows 0..K-1 at the bottom, B's
rows 0..K-1 turned 180 degrees as the top (`mitm.py`).

- Rows 0..1: 75,045 disjoint pairs. Rows 0..3: **11** pairs, 64 + 64 pieces with nothing in
  common. Rows 0..4: at best 2 pieces shared, rows 0..5: 8, rows 0..6: 17. Two random
  rows-0..3 bottoms share 19.2 pieces on average.
- 22 sandwiches (each pair both ways), 16 of them with a closable side frame (up to 15,840
  perfect side frames).
- The finalizer could not grow the middle (extinct by row 4 with `--keep_ring`, row 7 with
  `--free_sides`), but the diver could: the best **Frankenstein** board is
  `frankenstein_455.csv`: rows 0..3 of Dec21 line 2213 (`cb8s10b6w5k_b_rndb1787l5`) at the
  bottom, rows 0..3 of Dec18 line 1140 (`cb8s10b6w8k_a_rndb1553l1`) turned upside down on top,
  and the diver (`--pin_clue 1 --backtrack --end_dive 10000 --end_polish 20000`) filling the
  eight rows between: 455 edges, the centre clue in place. Plain dives reached 453.

## 7. The new tools (all in this folder)

| tool | what it does | needs |
|---|---|---|
| `ceiling.py` | proven edge ceiling per partial, `--target T` joint proofs or completions, `--grow D` frees the halo too | ortools |
| `solid_cpsat.py` | exact maximum break-free fill of any region (`--region EXPR`, `--min`) | ortools |
| `frame_closures.py` | exact count (and `--frames` output) of perfect frame closures | stdlib |
| `mitm.py` | disjoint bottoms paired into sandwich boards, with `--framed` side frames | stdlib |
| `partials_ranked.csv` | the corpus partials worth your time, best first: file, line, screen, best known, frame, ceiling, joint verdict, solid flag | |

Typical use:

```bash
python3 experiments/christmas_2026/ceiling.py partials.csv ceil.csv            # scan
python3 experiments/christmas_2026/ceiling.py partials.csv j.csv --from_ceiling ceil.csv \
    --target 466 --joint_time 900 --workers 3 --boards found466.csv             # hunt
python3 experiments/christmas_2026/solid_cpsat.py partials.csv solid.csv --keep_clue --min 248
```

## 8. Ideas for the next night

- **Feed the ceiling back into the beamer.** It costs seconds per partial, so the beamer (or
  a filter after it) could keep only partials whose ceiling is at least 466. That spends the
  dives where a record is still possible.
- **Teach the ceiling about the pool.** The holes split the pool exactly (section 4), so the
  joint question is a partition of 40 pieces into two piles of 20. Listing one hole's best
  piece sets and pricing the other hole with the leftovers settles the tight splits in
  seconds; branching first on the few contested pieces (five inner pieces on the 470
  partial) might settle the middle splits too.
- **The halo is the next frontier.** With row 10 and the centre block's outer columns free,
  the ceilings rise to 468-472 and the proofs stall after 10-15 minutes per split on 4 cores.
  An hour per split on a big machine could find the first 466 of this corpus there, or prove
  that even the halo cannot hold one. `ceiling.py --grow 1 --target 466` is ready.
- **Other block shapes.** The holes are where every break lives. A 7- or 9-wide block, or an
  off-centre one, changes the holes' shape, and the ceiling tells in seconds whether the
  new holes leave more room.
- **Solid needs a bigger stage.** Within the holes 248 is the end of the road for this corpus.
  249 must move some of the centre block or row 10, and CP-SAT on the full top five rows
  (bound 250) is the next exact fight.

## Thank you

A merry Christmas night (and day) it was. Thank you for the generous present and the
freedom to play. Nothing new to beat your records yet, but two ties, a two-bottomed
Frankenstein, a census that settles 249 for the whole corpus, and a little theorem per
partial that says where the next record can hide: for completions of these partials, in
four of them at most, and beyond that in the halo, where the pieces get to move.
